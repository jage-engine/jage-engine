// The sky and weather renderer (manual 38, "Rendering"): the physical sky, the sun's light, the fog, both cloud tiers and the rain,
// drawn by every renderer.
#include "jage/renderer/camera_depth.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/regions.hpp"
#include "mist.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/sim/sim.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/sky_tables.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/transform.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "cloud_domes.hpp"
#include "rain_cells.hpp"
#include "rain_impacts.hpp"

namespace jage::weather {

RenderClock render_clock(const renderer::RenderSettings& settings) {
    if (settings.sim_base_hz != 0) return {settings.sim_step, settings.sim_base_hz};
    const double seconds = std::isfinite(settings.time_seconds) ? std::max(0.0, settings.time_seconds) : 0.0;
    const auto ns = core::saturate_cast<std::int64_t>(std::round(seconds * 1e9));
    const auto rate = sim::project_base_hz();
    return {sim::steps_within(ns, rate), rate};
}

double render_seconds(const renderer::RenderSettings& settings) {
    return renderer::detail::picture_seconds(settings);
}

void RainTravel::advance(std::uint64_t id, const renderer::RenderSettings& settings, double seconds, const double (&speed)[2]) {
    const double dt = seconds - at;
    const bool same = world == id && at >= 0;
    // On leaving a whole picture keep both the distance and its time until the live clock catches up.
    if (same && dt < 0 && !settings.fixed_frames && settings.sim_base_hz && settings.sim_alpha < 1 &&
        dt >= -1.0 / static_cast<double>(settings.sim_base_hz) - 1e-9) return;
    const bool continuous = same && dt >= 0 && dt <= 1;
    for (int k = 0; k < 2; ++k) metres[k] = continuous ? metres[k] + speed[k] * dt : speed[k] * seconds;
    at = seconds;
    world = id;
}

namespace {
namespace r = rhi;
namespace rg = rendergraph;
namespace rn = renderer;
namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979323846;
constexpr double kQuantumDegrees = 0.25;   // the sun's direction steps the sky-view table is built for
constexpr float kAltitudeStep = 250.0f;    // the camera altitudes the table is built for (metres)
constexpr std::uint64_t kTableFrames = 16;  // frames from a new key to its table when frames follow each other
constexpr std::uint32_t kTableFade = 16;    // frames in which a new CPU table takes over from the one shown when frames follow each other
constexpr float kClimbShare = 0.75f;        // of the time a climbing camera takes from one altitude to the next: its tables fade that long,
constexpr float kClimbFade = 240.0f;        // at most so many frames
constexpr std::uint64_t kAirFrames = 4;     // frames from asking for an air to showing it in a fixed-rate run
constexpr std::size_t kKeptAirs = 8;        // the asked airs a fixed-rate run counts, as many as cached_tables keeps
constexpr std::uint64_t kTableSlack = 6;    // of them the last frames that hand no new rows to the pool
constexpr std::size_t kKeptTables = 24;    // the tables built last, shown again without a build
// the camera altitude the table is built for in a world with a fog layer: quarter scale heights up to eight of them, then the 250 m steps
float layer_altitude(float y, float height) {
    const float fine = height * 0.25f, band = 8.0f * height;
    if (y < band) return y < fine ? 2.0f : std::floor(y / fine) * fine;
    return std::max(std::floor(y / kAltitudeStep) * kAltitudeStep, std::floor(band / fine) * fine);
}
constexpr double kRegionLeadSeconds = 0.3;
constexpr float kSkyDiscScale = 1.0f;
// the sun's height below which a moon off the sun's vertical is the table's reference: nautical dusk, sin(-12 degrees)
constexpr float kMoonFrameBelow = -0.2079f;
// the moon's sky joins the table when the sun is under civil dusk (-6 degrees) and the moon over -11.5: elsewhere it is under 1/300 of it
constexpr float kMoonSkyBelow = -0.10453f, kMoonSkyAbove = -0.2f;
// the full moon stands opposite the sun (a phase that is not a number counts as full, as moon_direction takes it)
bool full_moon(const Sky& sky) { return sky.moon_phase == 0.5f || std::isnan(sky.moon_phase); }
bool moon_in_table(const Sky& sky, Vec3 sun_q, Vec3 moon_q) {
    return (!full_moon(sky) && sun_q.y < kMoonFrameBelow) || (sun_q.y < kMoonSkyBelow && moon_q.y > kMoonSkyAbove);
}
// the illuminance of a star of V magnitude 0 above the air, lux (Schaefer 1993: 1 foot-candle is 4.24e6 of them)
constexpr float kStarZero = 2.538e-6f;
// the Milky Way's luminance at the galactic centre, cd/m2: 1.5 times the dark sky's background of Falchi et al. 2016
constexpr float kMilkyWayCentre = 2.61e-4f;
// its texture: the whole sky in the stars' frame, octahedral, 512 x 512 (about 0.35 degrees a texel); one read a pixel
constexpr std::uint32_t kMilkyWaySize = 512;
// value noise periodic in x over `period` cells: the band closes on itself at the anticentre
float band_noise(float x, float y, int period, std::uint32_t seed) {
    const auto hash = [](std::uint32_t v) { v ^= v >> 16u; v *= 0x7feb352du; v ^= v >> 15u; v *= 0x846ca68bu; v ^= v >> 16u; return v; };
    const auto unit = [&](std::uint32_t v) { return static_cast<float>(hash(v) >> 8u) * (1.0f / 16777216.0f); };
    const float fx = std::floor(x), fy = std::floor(y);
    const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
    const auto wrap = [period](int i) { return static_cast<std::uint32_t>(((i % period) + period) % period); };
    float u = x - fx, v = y - fy;
    u = u * u * (3.0f - 2.0f * u);
    v = v * v * (3.0f - 2.0f * v);
    const std::uint32_t y0 = hash(static_cast<std::uint32_t>(iy) * 0x85ebca77u + seed), y1 = hash(static_cast<std::uint32_t>(iy + 1) * 0x85ebca77u + seed);
    const float a = unit(wrap(ix) * 0x9e3779b1u + y0), b = unit(wrap(ix + 1) * 0x9e3779b1u + y0), c = unit(wrap(ix) * 0x9e3779b1u + y1), d = unit(wrap(ix + 1) * 0x9e3779b1u + y1);
    return (a + (b - a) * u) + ((c + (d - c) * u) - (a + (b - a) * u)) * v;
}
// the band: 9 to 16 degrees wide, its bulge at the centre, clumps, and dark lanes along the plane; 1 at the centre's mean. The galactic
// pole at declination 27.13 and right ascension 192.86 degrees, the centre at -28.94 and 266.40, right ascension 0 up the meridian
std::vector<schema::Color> milky_way_texels(Vec3 axis, Vec3 noon) {
    const auto norm = [](double x, double y, double z, double out[3]) { const double l = std::sqrt(x * x + y * y + z * z); out[0] = x / l; out[1] = y / l; out[2] = z / l; };
    double pole[3], e1[3], e2[3], gp[3], gc[3];
    norm(static_cast<double>(axis.x), static_cast<double>(axis.y), static_cast<double>(axis.z), pole);
    // right ascension 0 towards the noon sun, on the celestial equator: defined at every latitude, the pole's too
    const double nd = static_cast<double>(noon.x) * pole[0] + static_cast<double>(noon.y) * pole[1] + static_cast<double>(noon.z) * pole[2];
    norm(static_cast<double>(noon.x) - pole[0] * nd, static_cast<double>(noon.y) - pole[1] * nd, static_cast<double>(noon.z) - pole[2] * nd, e1);
    e2[0] = pole[1] * e1[2] - pole[2] * e1[1]; e2[1] = pole[2] * e1[0] - pole[0] * e1[2]; e2[2] = pole[0] * e1[1] - pole[1] * e1[0];
    const auto at = [&](double dec, double ra, double out[3]) {
        const double d = dec * kPi / 180.0, a = ra * kPi / 180.0;
        for (int k = 0; k < 3; ++k) out[k] = pole[k] * dm::sin(d) + dm::cos(d) * (e1[k] * dm::cos(a) + e2[k] * dm::sin(a));
    };
    at(27.13, 192.86, gp);
    at(-28.94, 266.40, gc);
    const double gd = gc[0] * gp[0] + gc[1] * gp[1] + gc[2] * gp[2];
    norm(gc[0] - gp[0] * gd, gc[1] - gp[1] * gd, gc[2] - gp[2] * gd, gc);
    const double gq[3] = {gp[1] * gc[2] - gp[2] * gc[1], gp[2] * gc[0] - gp[0] * gc[2], gp[0] * gc[1] - gp[1] * gc[0]};
    std::vector<schema::Color> out(std::size_t{kMilkyWaySize} * kMilkyWaySize);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.milky_way", "weather", kMilkyWaySize, 16, [&](std::size_t b0, std::size_t b1) {
        for (std::size_t y = b0; y < b1; ++y) {
            for (std::uint32_t x = 0; x < kMilkyWaySize; ++x) {
                // the octahedral texel's direction, +y the upper half (sky.slang's sky_octahedral)
                const double px = (x + 0.5) / kMilkyWaySize * 2.0 - 1.0, pz = (static_cast<double>(y) + 0.5) / kMilkyWaySize * 2.0 - 1.0;
                double n[3] = {px, 1.0 - std::fabs(px) - std::fabs(pz), pz};
                if (n[1] < 0) { const double ox = n[0], oz = n[2]; n[0] = (1.0 - std::fabs(oz)) * (ox >= 0 ? 1.0 : -1.0); n[2] = (1.0 - std::fabs(ox)) * (oz >= 0 ? 1.0 : -1.0); }
                norm(n[0], n[1], n[2], n);
                const float b = static_cast<float>(dm::asin(std::clamp(n[0] * gp[0] + n[1] * gp[1] + n[2] * gp[2], -1.0, 1.0)));
                float v = 0;
                if (std::fabs(b) < 0.6f) {
                    const float l = static_cast<float>(dm::atan2(n[0] * gq[0] + n[1] * gq[1] + n[2] * gq[2], n[0] * gc[0] + n[1] * gc[1] + n[2] * gc[2]));
                    const auto ex = [](float x) { return static_cast<float>(dm::exp(static_cast<double>(x))); };
                    const float core = ex(-l * l / 0.81f), width = 0.09f + 0.07f * core;
                    const float band = ex(-b * b / (2.0f * width * width)) * (0.3f + 0.7f * core) + 0.8f * ex(-(l * l + b * b) / 0.06f);
                    const float u = l / (2.0f * static_cast<float>(kPi)) + 0.5f;
                    const float clumps = 0.6f + 0.8f * (band_noise(u * 44.0f, b * 7.0f, 44, 0x27d4eb2fu) * 0.6f + band_noise(u * 132.0f, b * 19.0f, 132, 0x165667b1u) * 0.4f);
                    const float lane = band_noise(u * 32.0f, b * 14.0f, 32, 0xd3a2646cu);
                    const float lanes = 1.0f - 0.7f * std::clamp((lane - 0.45f) / 0.3f, 0.0f, 1.0f) * ex(-b * b / 0.0032f);
                    v = band / 1.8f * clumps * lanes;
                }
                // one byte a texel: the square root of the band over 1.5, sky.slang squares it back
                const float e = std::sqrt(std::clamp(v / 1.5f, 0.0f, 1.0f));
                out[y * kMilkyWaySize + x] = schema::Color{e, e, e, 1.0f};
            }
        }
    }, &done, nullptr, false});
    jobs::wait(done);
    return out;
}
constexpr const char* kSkyShader = "JAGE/PhysicalSky";
constexpr float kCloudMarchFar = 40000.0f;  // m, where a closed deck's march ends
constexpr double kCloudsFar = 120000.0;     // m, where a broken cover's ends (clouds.slang's kLayerReach)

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
    [[nodiscard]] std::uint32_t slot(std::string_view name) const { for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return r::kNoParameterSlot; }
};

shaders::CompileRequest request(r::Device& dev, std::string_view file, std::string_view entry, shaders::Stage stage, std::span<const std::string_view> defines = {}) {
    shaders::CompileRequest req;
    req.defines.assign(defines.begin(), defines.end());
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "weather"), file);
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = std::string(entry);
    req.stage = stage;
    req.target = r::shader_target(dev);
    req.site = "weather/render.cpp";
    return req;
}

// the stages the first frame with volumetric clouds and the first with rain build
struct WeatherStage { const char* file; const char* entry; shaders::Stage stage; };
constexpr WeatherStage kCloudStages[] = {{"clouds.slang", "vsMain", shaders::Stage::Vertex}, {"clouds.slang", "fsHistory", shaders::Stage::Fragment}, {"clouds.slang", "fsComposite", shaders::Stage::Fragment}, {"clouds.slang", "fsCompositeOverWater", shaders::Stage::Fragment},
                                         {"clouds.slang", "fsShadowMap", shaders::Stage::Fragment}, {"clouds.slang", "fsSkyDeck", shaders::Stage::Fragment},
                                         {"clouds.slang", "fsMarchField", shaders::Stage::Fragment}, {"clouds.slang", "fsLayerShadowMap", shaders::Stage::Fragment}};
// the march's smaller forms (manual 38, "The march's forms"): the one without the second layer, the one without the land and the spread either
struct CloudMarchForm { std::array<std::string_view, 2> defines; const char* march; const char* shadow; };
constexpr CloudMarchForm kMarchForms[] = {{{"JAGE_CLOUD_LAND=1", "JAGE_CLOUD_SECOND=0"}, "weather-clouds-march-land", "weather-clouds-shadow-map-land"},
                                      {{"JAGE_CLOUD_LAND=0", "JAGE_CLOUD_SECOND=0"}, "weather-clouds-march-plain", "weather-clouds-shadow-map-plain"}};
// the march by groups of rays, which any core takes, where the device writes its targets so (manual 38, "The march")
constexpr std::uint32_t kMarchGroup = 8;  // clouds.slang's
bool march_in_groups(const r::Device& dev) {
    const r::Capabilities& caps = dev.capabilities();
    const std::uint32_t usage = r::TextureUsage::Storage | r::TextureUsage::Sampled;
    return caps.compute && caps.storage_textures && caps.binding != r::BindingModel::TextureSlots && dev.supports_format(r::Format::RGBA16Float, usage) && dev.supports_format(r::Format::RG32Float, usage) &&
           dev.supports_format(r::Format::R8Unorm, usage | r::TextureUsage::SampledLinear);
}
WeatherStage march_stage(const r::Device& dev) {
    if (march_in_groups(dev)) return {"clouds_march.slang", "csMarch", shaders::Stage::Compute};
    return {"clouds.slang", "fsMarch", shaders::Stage::Fragment};
}
constexpr WeatherStage kCloudMotionStage = {"clouds.slang", "fsCompositeMotion", shaders::Stage::Fragment};
constexpr WeatherStage kRainStages[] = {{"rain.slang", "vsMain", shaders::Stage::Vertex}, {"rain.slang", "fsMain", shaders::Stage::Fragment}, {"rain.slang", "vsSheet", shaders::Stage::Vertex}, {"rain.slang", "fsSheet", shaders::Stage::Fragment}};
constexpr WeatherStage kSheetForms[] = {{"rain.slang", "fsSheetLines", shaders::Stage::Fragment}, {"rain.slang", "fsSheetPlain", shaders::Stage::Fragment}, {"rain.slang", "fsSheetPatches", shaders::Stage::Fragment}};
constexpr WeatherStage kSplashStage = {"rain.slang", "vsSplash", shaders::Stage::Vertex};
constexpr WeatherStage kFindDrops = {"rain.slang", "csFind", shaders::Stage::Compute};
constexpr WeatherStage kLightDrops = {"rain.slang", "csDrops", shaders::Stage::Compute};
constexpr WeatherStage kOrderDrops = {"rain_order.slang", "csOrder", shaders::Stage::Compute};
constexpr WeatherStage kDrawDrops = {"rain.slang", "vsDrops", shaders::Stage::Vertex};
constexpr WeatherStage kRainTriangle = {"rain.slang", "vsRainDepth", shaders::Stage::Vertex};
constexpr WeatherStage kRainDepth = {"rain.slang", "fsRainDepth", shaders::Stage::Fragment};

// source: own, manual 38 "Rain"
bool share_drop_light(const r::Device& dev) {
    const r::Capabilities& caps = dev.capabilities();
    return caps.compute && caps.compute_buffers && caps.storage_buffers_graphics && caps.indirect_draws && caps.binding != r::BindingModel::TextureSlots;
}

bool compile(r::Device& dev, std::string_view file, std::string_view entry, shaders::Stage stage, Shader& out, std::string& error, std::span<const std::string_view> defines = {}) {
    const shaders::UncheckedAnswers for_a_frame;
    out.result = shaders::compile(request(dev, file, entry, stage, defines));
    if (!out.result.ok) { error = std::string(file) + " " + std::string(entry) + ": " + out.result.diagnostics; return false; }
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage == shaders::Stage::Vertex ? r::ShaderStage::Vertex : stage == shaders::Stage::Compute ? r::ShaderStage::Compute : r::ShaderStage::Fragment;
    sd.code = out.result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) std::copy_n(out.result.threadgroup.begin(), 3, sd.threadgroup);
    sd.code_hash = out.result.key;
    sd.name = "weather";
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) { error = "create_shader failed for " + std::string(file) + " " + std::string(entry); return false; }
    return true;
}

float luminance(Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

// What the source works out each frame and the features draw from.
struct Shared {
    std::uint32_t rain_pipelines = 0;  // the rain's pipelines that stand
    bool sky = false, weather = false;
    float table_ev100 = 15;  // the sky table on screen
    float cloud_ev100 = 15;  // the march and history targets follow the camera
    bool volumetric = false, layer = false, rain = false;
    double seconds = 0;
    GustPlace gust_place;
    std::uint64_t world = 0;                  // the id of the frame's
    float sunlight = 1;  // the mean of the sunlight the clouds let through
    float coverage = 0, density = 0, skew[2] = {0, 0};  // skew: a cloud's lean downwind per metre above the deck's base
    // the drift: the way of the wind negated, in double (manual 38); its direction, the cirrus' axis
    double drift[2] = {0, 0};        // with flat_origin: from the frame's coordinates to the clouds' plan
    double flat_origin[2] = {0, 0};  // a Flat world's origin, whose move leaves the clouds where they stand
    float drift_dir[2] = {1, 0};
    CloudSky rain_sky;           // where the frame's rain falls: the weather outside the zones, those in reach, the drift, the land
    rn::RainShowers showers;     // as the shaders read it, the weather map's corner aside
    float rain_even = 0, rain_between = 0;  // the rain that falls all over, and what falls between the showers of a broken sky
    [[nodiscard]] float veil_rain() const { return rain_even < rain_sky.weather.rain ? showers.from_clouds : 0.0f; }  // a closed deck's is the haze's
    double cirrus_offset[2] = {0, 0};  // the cirrus fibres' frame's offset, along in fibre lengths and across in m, taken up on each turn
    double cirrus_at_camera[2] = {0, 0};  // the frame camera's spot in that frame from the pushed constants
    float altitude = 1500, thickness = 1800;
    std::uint32_t seed = 1;
    // the clouds' shell, the weather map's runtime texture and corner, the types' columns (manual 38, "The cloud model")
    float shell[2] = {1500, 1800};
    float deck[2] = {1500, 1800};             // the map's types' base and top over level country: the lean's origin, the far deck's band, the shell beyond the land
    float zone_types[2] = {1, 0};             // the types of every zone the world holds (none: an empty range)
    std::uint64_t cloud_map = 0, cloud_relief = 0;  // the relief is the layer's
    double map_corner[2] = {0, 0};
    float map_types[2] = {0, 1}, map_type = 0.5f;  // the types the shown map holds, the type it was built at
    CloudTypeColumns types{};
    // the land under the clouds at the frame's wind, the way of the moisture at the summits, every zone of the world, the second layer (manual 38)
    std::shared_ptr<const CloudGroundMap> ground;
    double moist[2] = {0, 0};
    std::vector<ResolvedZone> all_zones;
    ResolvedWeather clouds;                   // the weather the clouds are drawn for, its heights as they are set
    bool second = false;
    float shells[4] = {1500, 1800, 0, 0}, second_plane = 3200;  // the lowest base and highest top of each layer, 0 0 where it is off; `shell` spans them
    float second_wind[3] = {0, 0, 3200};      // the second layer's lean and the height it starts at
    CloudTypeColumns second_types{};
    bool on_land = false, uneven = false;     // the march reads each cloud's place; the lower layer's heights are fewer beyond the land and the zones
    std::uint64_t cloud_places = 0, cloud_ground = 0;  // the runtime textures of the weather map's `clouds` and of the land's map
    // the detail erosion and the near span (manual 38, "Detail", "Flying through"): the settings' switches over the tier
    bool cloud_detail = true, cloud_near = true;
    // the alto shell's cover and steps, the cirrus volume's cover and steps, the far deck (manual 38, "Switches")
    float alto_cover = 0, cirrus_cover = 0;
    std::uint32_t alto_steps = 0, cirrus_steps = 0;
    bool far_deck = true;
    std::uint64_t cloud_mean = 0;   // the runtime texture of the column means' table
    std::uint64_t cloud_map_key = 0;  // what the shown weather map was built for
    // the clouds' shadow map (manual 38, "Cloud shadows"): texels across (0 none), 1 / the even dimming the main light carries (0: not the clouds' light)
    std::uint32_t shadow_size = 0;
    bool shadow_lights = true;  // the lit shaders read it beside the light shafts
    float shadow_undim = 0;
    bool shadow_read = false;       // the last camera's main light read it
    float shadow_share = 1;         // the new map's share while it fades in over the last one
    float shadow_deck = 0;          // the layer tier's: the share of the light its closed deck scatters down (layer_deck_light)
    std::uint32_t layer_shadow_draws = 0;
    std::uint32_t land_draws = 0, tile_draws = 0, tile_rows = 0;
    bool spans_read = false;
    bool cloud_whole_rays = false;            // the march takes no spans (set_cloud_spans)
    double cloud_empty_at[3] = {0, 0, 0};    // a place and how far round it the tiles are told to hold no cloud (empty_cloud_tiles)
    std::uint64_t shadow_bytes = 0;  // the maps and the decks on the device
    std::uint32_t decks = 0;        // decks drawn whole
    // the sky deck of the environment bake: drawn for deck_key from deck_spot (in the world, whatever its origin) while deck_on
    bool deck_on = false, deck_shown = false;  // shown: the bake reads one
    std::uint64_t deck_key = 0;
    double deck_spot[3] = {0, 0, 0};
    // the body that lights the clouds (the moon's once brighter at the shell's top), its irradiance at the shell's base and top
    float sun_direction[3] = {0, 1, 0}, sun_irradiance[3] = {0, 0, 0}, sun_top[3] = {0, 0, 0};
    float ambient_top[3] = {0, 0, 0}, ambient_low[3] = {0, 0, 0};
    float air[4] = {0, 0, 0, 0}, air_heights[2] = {8000, 1200};  // the Weather's medium: the sky's atmosphere at sea level
    float fog_layer[2] = {0, 150};   // the Weather's fog layer: its extinction per metre at sea level and its scale height
    std::uint64_t sky_view = 0;      // the sky-view table (the clouds' in-scatter), its sun and horizon
    float sky_sun[3] = {0, 1, 0}, sky_horizon = 0;
    CloudDebug cloud_debug = CloudDebug::Off;
    CloudShading cloud_shading = CloudShading::Shell;
    bool cloud_field = false;  // CloudForm::Field: the one form of before
    bool pipeline_waits = false;  // the frame left the clouds under the water, or the layer without its shadow: the pipeline is on its way
    float cloud_fade = 1;      // the volumetric clouds' share over the layer while they fade in after their noise's load
    float cloud_light = 1;
    bool cloud_full_resolution = false;       // the march at full resolution (the tests' reference)
    bool cloud_reference = false;             // fine steps a quarter of the tier's over at most 4096 (set_cloud_reference)
    std::uint32_t cloud_span = 2;             // pixels per march texel along each axis: 2 at High, 4 at Medium and Low, 1 at full resolution, or the renderer key's
    bool cloud_whole_form = false;            // the whole form of the march whatever the sky has (set_cloud_whole_form)
    bool cloud_drawn_march = false;           // the march drawn where the device could run it by groups, in its whole form (set_cloud_march_groups)
    std::uint32_t march_groups = 0;           // the groups of rays the last march ran as, 0 where it was drawn
    std::uint32_t march_form = 0;             // the form the last march took: 0 the whole one, 1 without the second layer, 2 without the land too
    std::uint32_t cloud_steps = 128;          // the most steps a march ray takes: 128, 96 or 64 by the tier, or the renderer key's
    std::uint32_t cloud_history_span = 1;     // pixels per history texel along each axis: 1, or 2 by the renderer key
    bool fog_off = false;                     // the opaques and the water without the medium's fog: the cost's reference (set_fog)
    std::uint32_t cloud_resets = 0;           // history resets and teleports; the clouds start their history when it moves
    WindWay way;                              // how far the wind has carried the clouds and the gusts by this frame
    std::uint32_t still_resets = 0;           // history resets alone: a still, which anchors the drift
    std::uint32_t cloud_history_frames = 0;   // the frames the clouds' history held after the last frame
    float rain_amount = 0, rain_density = 1, wind[3] = {0, 0, 0};
    bool cloud_near_drew = false;             // the last frame's near span drew
    std::uint64_t cloud_history_bytes = 0;    // the history targets the clouds hold
    std::uint64_t cloud_noise_bytes = 0;      // the noises the feature holds on the device
    double cloud_noise_ms = 0;                // the noises' read or build and upload, once per feature
    bool cloud_noise_cached = false;
    std::uint32_t rain_drawn = 0;
    bool rain_drops = true, rain_hits = false;  // the drops in the air; the impacts, which draw their splashes
    RainImpacts impacts;
    // the weather zones (manual 38, "Weather zones"): the world's weather outside them, every zone in blending order, the frame's
    // records of the eight nearest the camera (the fog along the view rays, the clouds' cover, the rain) and the medium they blend from
    ResolvedWeather outside;
    std::vector<ResolvedZone> zones;
    std::array<rn::WeatherZoneGpu, rn::kWeatherZones> zone_records{};
    std::uint32_t zone_count = 0;
    float zone_fog_base = 0;
    // whether the march and the shadow map take more than one layer over level country
    [[nodiscard]] bool layered() const { return on_land || uneven || second; }
    // cloud_ground.slang's CloudLandBlock for positions from a spot of the world
    void land_block(double x, double z, float (&b)[7][4]) const;
    [[nodiscard]] CloudSky sky_of(const ResolvedWeather& w, std::span<const ResolvedZone> zones_of) const { return {w, zones_of, {drift[0] - flat_origin[0], drift[1] - flat_origin[1]}, {moist[0], moist[1]}, ground.get()}; }
};

void put(float (&dst)[4], double x, double y, double z, double w) { dst[0] = static_cast<float>(x); dst[1] = static_cast<float>(y); dst[2] = static_cast<float>(z); dst[3] = static_cast<float>(w); }
void Shared::land_block(double x, double z, float (&b)[7][4]) const {
    const CloudGround* g = ground != nullptr && cloud_ground != 0 ? ground->ground.get() : nullptr;
    for (auto& row : b) put(row, 0, 0, 0, 0);
    if (g != nullptr) {
        put(b[0], g->x - x, g->z - z, 1.0 / (g->texel * g->width), 1.0 / (g->texel * g->depth));
        put(b[1], g->centre[0] - x, g->centre[1] - z, g->half[0], g->half[1]);
        put(b[2], static_cast<double>(ground->low), static_cast<double>(ground->span), clouds.cloud_altitude_above == CloudHeight::Ground ? 1 : 0, 0.5 / g->width);
    }
    put(b[3], static_cast<double>(clouds.cloud_terrain), static_cast<double>(clouds.cloud_peaks), static_cast<double>(clouds.cloud_spread), g != nullptr ? static_cast<double>(ground->gather) : 0.0);
    // the moisture's turns at the spot, in double before they narrow
    const double ax = x * kAirPlace + moist[0], az = z * kAirPlace + moist[1], a = ax * kAirWaves[0] + az * kAirWaves[1], c = ax * kAirWaves[2] + az * kAirWaves[3];
    put(b[4], a - std::floor(a), c - std::floor(c), static_cast<double>(clouds.cloud_altitude), on_land ? 1 : 0);
    if (second) put(b[5], static_cast<double>(clouds.second_coverage), static_cast<double>(clouds.second_density), static_cast<double>(clouds.second_type - map_type), static_cast<double>(second_plane));
    put(b[6], static_cast<double>(clouds.cloud_type), static_cast<double>(cloud_type_column(types, clouds.cloud_type).base), static_cast<double>(altitude), static_cast<double>(clouds.second_altitude));
}

[[nodiscard]] float composite_exposure(const rn::Renderer& renderer, float ev100) {
    return static_cast<float>(std::exp2(static_cast<double>(ev100) - rn::kReferenceEv100)) * renderer.frame_pre_exposure();
}

static_assert(sizeof(rn::WeatherZoneGpu) == kZoneRecordFloats * sizeof(float), "a zone record is twenty-four floats");
rn::WeatherZoneGpu zone_record(const ResolvedZone& z, float sea) {
    float f[kZoneRecordFloats];
    weather::zone_record(z, sea, f);
    rn::WeatherZoneGpu g;
    std::memcpy(&g, f, sizeof g);
    return g;
}

// the most rain within `reach` metres of a point: the weather there and at the corners of two boxes, and every zone that reaches so far
// a drop of the mean size falls at 6.5 m/s relative to the air, which the wind carries along (less than aloft, near the ground)
constexpr float kRainFall = 6.5f, kRainDrift = 0.7f;
constexpr float kRainShutter = 1.0f / 60.0f;  // the seconds a drop blurs over
constexpr float kRainShown = 12.0f;    // the light a drop shows over its own: at 5 no rain is seen against an open sky
constexpr float kImpactsRain = 30.0f;  // metres round the camera whose rain leaves impacts
constexpr float kShowerReach = 1200.0f;  // metres the shower round a camera reaches where no march draws it
float rain_around(const CloudSky& sky, const schema::Vec3d& c, float reach) {
    if (sky.zones.empty() && !(sky.weather.rain_from_clouds > 0)) return sky.weather.rain;
    const auto at = [&](const schema::Vec3d& p) { return rain_here(sky, blend_zones_world(sky.weather, sky.zones, p), p); };
    float most = at(c);
    for (int k = 0; k < 16; ++k) {
        const double side = static_cast<double>(reach * (k < 8 ? 0.577f : 0.29f));
        most = std::max(most, at({c.x + ((k & 1) != 0 ? side : -side), c.y + ((k & 2) != 0 ? side : -side), c.z + ((k & 4) != 0 ? side : -side)}));
    }
    for (const ResolvedZone& z : sky.zones)
        if (zone_distance(z, c.x, c.y, c.z) < static_cast<double>(reach)) most = std::max(most, z.weather.rain);
    return most;
}

struct CloudParams {
    float camera[4], right[4], up[4], forward[4], sun_dir[4], sun_irradiance[4], ambient_top[4], ambient_low[4], sky_sun[4], cloud[4], slab[4], target[4], air[4], air_heights[4], wind[4];
    float prev_view_projection[16], projection[16], history[4], frame[4], sample[4];
    float zones[4], fog_layer[4];
    float march[4], map[4], light[4], light_march[4], sun_top[4], type_column[kCloudTypes][4], type_profile[kCloudTypes][4], quantile[8];
    float detail[4], turned[4], nearby[4], erosion[4], layers[4], layer_march[4], origin[4], cirrus[4], shadow_map[4];
    rn::WeatherZoneGpu zone[rn::kWeatherZones];
    rn::LightShaftsBlock shafts;
    float land[7][4], shells[4], open[4], wind_second[4], second_column[kCloudTypes][4];
    float rain[4][4];  // RainField's rows from the march's origin, the rain that falls all over
    float tiles[4], spans[4];
};
static_assert(sizeof(CloudParams) == 2752, "CloudParams mirrors clouds.slang");
static_assert(WeatherMap::kTexel * WeatherMap::kSize == 98304.0, "sky_clouds.slang's kCloudWindow");
struct CloudPush {
    std::uint32_t depth = 0, cloud = 0, cloud_depth = 0, sampler = 0, sky_view = 0, sky_sampler = 0, history = 0, history_aux = 0;
    std::uint32_t weather_map = 0, noise = 0, wrap_sampler = 0, detail = 0, mean = 0;
    float exposure = 1;
    std::uint32_t cells = 0, water = 0, water_side = 0, places = 0, ground = 0, relief = 0, land = 0, tiles = 0, spans = 0, seen = 0;
};
static_assert(sizeof(CloudPush) == 96, "CloudPush mirrors clouds.slang");
// the shadow map's texels across at High and Medium, the warp's square root of its offset (m), its reach (m); a quarter of its rows a frame, drawn
// whole when its centre moves a 512 m step, the light turns by half a degree or the drift jumps 20 m (manual 38, "Cloud shadows")
constexpr std::uint32_t kShadowHigh = 384, kShadowMedium = 256, kShadowLow = 192, kShadowBands = 4;
constexpr float kShadowNear = 20.0f, kShadowReach = 60000.0f, kShadowTurn = 0.99996f;
constexpr double kShadowSnap = 512.0, kShadowDrift = 20.0, kLayerSlide = 64.0;
constexpr float kLayerUnder = 256.0f;  // m the camera rises or falls before the layer's map is drawn again
constexpr std::uint32_t kCloudTiles = WeatherMap::kSize / 8, kSpanPixels = 8;
constexpr double kTileStep = 32.0, kTileDrift = 48.0;  // m of drift from one table of the tiles to the next, and the most a table is read at
constexpr std::uint32_t kTileParts = 2 * kCloudTiles, kPartRows = 8;  // the parts of the tiles, and the rows of them in one frame of live play
static_assert(kCloudTiles == 128 && kTileParts == 256, "clouds.slang's kTiles and kParts");
constexpr float kLandAirSteps = 8192.0f;  // of the moisture's turn between two drawings of the land's map: half a metre of a summit's cloud
constexpr float kLayerLean = 16.0f;    // m the heaps' shadow moves against the light's straight way, which the lookups take, before that
constexpr double kShadowFade = 1.0;    // s a map whose middle moved fades in over the one before it
constexpr std::uint32_t kShadowStands = 60;  // frames at one moment before the fade goes on by frames: a simulation's clock moves by steps
constexpr double kShadowWait = 2048.0;  // m the camera may be off the middle while a fade runs; farther off that fade ends at once
constexpr float kShadowJump = 0.9994f;  // the cosine of 2 degrees: a light that turned further in one frame starts the map anew
float shadow_warp() { return 1.0f / (std::sqrt(kShadowReach + kShadowNear * kShadowNear) - kShadowNear); }
// the sky deck's texels (sky.slang's kSkyDeckRows), an eighth of its rows a frame; drawn from a spot on this grid, again once the
// camera is the reach from it: half of level ground's light comes from within the clouds' base height, 1500 m
constexpr std::uint32_t kDeckW = 128, kDeckH = 32, kDeckBands = 8, kDeckRows = kDeckH / kDeckBands;
constexpr double kDeckStep = 512.0, kDeckReach = 1024.0;
// the detail's curl; the near span's reach, fold, fade and least step (manual 38, "Detail", "Flying through")
constexpr float kDetailCurl = 60.0f;
constexpr float kNearSplit = 200.0f, kNearFoldStart = 50.0f, kNearFoldEnd = 150.0f, kNearFade = 30.0f, kNearStepMin = 12.0f;
// the alto shell and the cirrus volume (manual 38, "The alto shell and the cirrus"): heights, steps per tier, the alto's share of a deck
constexpr float kAltoBase = 4200.0f, kAltoTop = 5000.0f, kCirrusBase = 8700.0f, kAltoShare = 0.7f;
constexpr std::uint32_t kAltoStepsHigh = 16, kAltoStepsMedium = 8, kCirrusSteps = 2;
// the noises' period (24 km); the cirrus fibres' frame's (both families' tiles, 900 and 1620 m) and their length (clouds.slang)
constexpr double kCloudFadeNs = 1e9;  // the fade of the volumetric clouds that arrive in live play
constexpr double kMeanFadeNs = 0.25e9;  // a new seed's mean sunlight in the shafts over the last one's
constexpr double kCloudBlinkNs = 0.25e9;  // clouds that arrive within it (a warm cache at a scene's start) stand at once
constexpr double kNoisePeriod = 24000.0, kCirrusFibrePeriod = 8100.0, kCirrusFibreLength = 4.0;
static_assert(static_cast<long>(kNoisePeriod) % static_cast<long>(CloudNoise::kTile) == 0 && static_cast<long>(kNoisePeriod) % (2 * static_cast<long>(CloudNoise::kDetailTile)) == 0,
              "the noises' offset wraps at a common period of the shape, the detail and its octaves");
// the march: the fine step's metres per square root metre of distance and its least, the empty-space step in fine steps (manual 38, "The march")
constexpr float kFineStepScale = 1.0f, kFineStepMin = 16.0f, kCoarseSteps = 3.0f;
// the light march: six steps from 50 m growing by 1.4, the first two through the shape noise, one long sample 2 km out standing for 600 m,
// each sample within a cone of 0.15 m per metre; the reference splits every step in four, the same share through the shape noise
constexpr float kLightFirst = 20.0f, kLightGrowth = 1.8f, kLightLong = 2000.0f, kLightLongLength = 600.0f, kLightCone = 0.15f;
constexpr float kLightSteps = 6.0f, kLightShapeSteps = 4.0f;
// a pixel's history spans 32 frames: 8 own samples at half resolution and 2 at quarter, where the march takes a block's pixels in this order
constexpr std::uint32_t kHistoryFrames = 32;
constexpr float kHistoryStops = 8;  // the exposure's largest change in a frame that the clouds' half-float history and a CPU table's fade follow
// a weather map after the first builds 32 of its 1024 rows a frame, behind the shown one (manual 38, "The cloud model")
constexpr std::uint32_t kMapRowsPerFrame = 32;
constexpr int kSampleOrder[4][2] = {{0, 0}, {1, 1}, {1, 0}, {0, 1}};
constexpr int kSampleOrderQuarter[16][2] = {{0, 0}, {2, 2}, {2, 0}, {0, 2}, {1, 1}, {3, 3}, {3, 1}, {1, 3}, {1, 0}, {3, 2}, {3, 0}, {1, 2}, {0, 1}, {2, 3}, {2, 1}, {0, 3}};
struct RainParams {
    float view_projection[16], camera[4], wind[4], density[4], target[4], lens[4];
    float zones[4];
    rn::WeatherZoneGpu zone[rn::kWeatherZones];
    float origin[4];                               // the render origin
    float overhead[3][4], deck[4];                 // the map from above, the clouds' underside
    float camera_motion[4];                        // the camera's velocity
    float kind[8][4], sheet[4], reach[2][4];       // the lattices of the drops and of the sheets behind them (rain_cells.hpp)
};
static_assert(sizeof(RainParams) == 1968, "RainParams mirrors rain.slang");
struct RainCellBlock { RainCell cell[kRainCells]; };
constexpr std::uint32_t kSheets = 30;
struct RainSheetBlock {
    RainCell cell[kSheets];
    float lattice[kSheets][32][4];
};
static_assert(sizeof(RainSheetBlock) == 15840, "RainSheetBlock mirrors rain.slang");

// Each patch reads the same four corners as value_noise2 over [33, 41] by [35.6, 38.4].
// source: own, manual 38 "Rain"
void sheet_lattice(std::uint32_t key, float (&patches)[32][4]) {
    const std::uint32_t own = detail::mix32((key >> 9u) * 0x9E3779B1u);
    float grid[5][9];
    for (std::uint32_t y = 0; y < 5; ++y) {
        const std::uint32_t row = detail::mix32((35u + y) * 0x85ebca77u + own);
        for (std::uint32_t x = 0; x < 9; ++x) grid[y][x] = detail::unit(detail::mix32((33u + x) * 0x9e3779b1u + row));
    }
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 8; ++x) {
            float* p = patches[y * 8 + x];
            p[0] = grid[y][x]; p[1] = grid[y][x + 1]; p[2] = grid[y + 1][x]; p[3] = grid[y + 1][x + 1];
        }
}

struct RainPush { std::uint32_t depth, overhead, overhead_size, cloud_map, cloud_sampler, land_map, pad[2]; };
static_assert(sizeof(RainPush) == 32, "RainPush mirrors rain.slang");
// a block of impacts whose splashes one draw makes, five droplets each
constexpr std::uint32_t kSplashBlock = 256, kSplashVertices = 30;
struct SplashParams { float impact[kSplashBlock][8]; };
static_assert(sizeof(SplashParams) == 8192, "SplashParams mirrors rain.slang");

// The EV100 the weather presents at: a Fixed or Physical frame camera's own, a metering one's last in whole stops that move
// once it is 0.6 stops away (`held`), so the half-float clouds hold a night as a day and the tables keep their key while it adapts
float presentation_ev100(const rn::Renderer& r, const rn::ExtractedCamera& c, float& held) {
    if (c.valid && c.camera.exposure_mode != rn::ExposureMode::Auto) return held = static_cast<float>(rn::camera_ev100(c.camera));
    const double ev = std::clamp(static_cast<double>(r.stats().exposure_ev100), -10.0, 24.0);
    if (std::fabs(ev - static_cast<double>(held)) > 0.6 || held != std::round(held)) held = static_cast<float>(std::round(ev));
    return held;
}

std::atomic<RainWaterQuery> g_rain_water{nullptr};

struct Basis { Vec3 position, right, up, forward; };
Vec3 unit(Vec3 v) { const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); return l > 0 ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 0, -1}; }
Basis basis_of(const rn::Mat4& w) {
    Basis b;
    b.position = {w.m[12], w.m[13], w.m[14]};
    b.right = unit({w.m[0], w.m[1], w.m[2]});
    b.up = unit({w.m[4], w.m[5], w.m[6]});
    const Vec3 back = unit({w.m[8], w.m[9], w.m[10]});
    b.forward = {-back.x, -back.y, -back.z};
    return b;
}
// the camera in the world: the renderer's is relative to its render origin, the weather's zones, clouds and drops are the world's
Basis world_basis(const rn::Mat4& w, const schema::Vec3& origin) { rn::Mat4 m = w; m.m[12] += origin.x; m.m[13] += origin.y; m.m[14] += origin.z; return basis_of(m); }
void set4(float (&dst)[4], float x, float y, float z, float w) { dst[0] = x; dst[1] = y; dst[2] = z; dst[3] = w; }

// n x n x depth texels of `texel` bytes each into `t` by `cl`: rows padded to 256 bytes, slices at 512-byte offsets (D3D12's footprint); the
// staging buffer, invalid on failure, is the caller's to destroy once the list is submitted
r::BufferHandle upload_texels(r::Device& dev, r::CommandList& cl, r::TextureHandle t, std::uint32_t n, std::uint32_t depth, std::uint32_t texel, std::span<const std::uint8_t> bytes) {
    const std::uint32_t row = n * texel, pitch = (row + 255u) & ~255u;
    const std::uint64_t slice = ((static_cast<std::uint64_t>(pitch) * n) + 511u) & ~std::uint64_t{511u};
    std::vector<std::uint8_t> joined;
    if (slice != std::uint64_t{row} * n) {
        joined.assign(static_cast<std::size_t>(slice * depth), 0);
        for (std::uint32_t z = 0; z < depth; ++z)
            for (std::uint32_t y = 0; y < n; ++y) std::memcpy(joined.data() + static_cast<std::size_t>(slice * z) + static_cast<std::size_t>(y) * pitch, bytes.data() + (static_cast<std::size_t>(z) * n + y) * row, row);
        bytes = joined;
    }
    r::BufferDesc bd;
    bd.size = bytes.size();
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::CopySource;
    bd.name = "weather-cloud-noise-staging";
    const r::BufferHandle staging = dev.create_buffer(bd, bytes);
    if (!staging.valid()) return staging;
    const r::TextureBarrier to_copy[] = {{t, r::ResourceState::Common, r::ResourceState::CopyDest}};
    cl.barrier(to_copy, {});
    for (std::uint32_t z = 0; z < depth; ++z) {
        r::TextureRegion region;
        region.z = z;
        region.width = n;
        region.height = n;
        region.depth = 1;
        cl.copy_buffer_to_texture(staging, slice * z, pitch, t, region);
    }
    const r::TextureBarrier to_read[] = {{t, r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
    cl.barrier(to_read, {});
    return staging;
}

// The process's noises (manual 38, "The shape noise"): the derivation cache's bytes when their hashes hold, else built and stored there
struct SharedNoise { std::shared_ptr<const CloudNoise> noise; double ms = 0; bool cached = false; };
struct NoiseStore {
    std::mutex m;
    std::weak_ptr<const CloudNoise> held;  // the features hold the noise while they draw; with none of them it is freed
    std::weak_ptr<CloudNoiseLoad> load;    // the load the sources wait for, one for all of them
    std::string directory;                 // empty: the engine's derivation cache
    double ms = 0;
    bool cached = false, holding = false;
    SharedNoise keep(CloudNoise&& built) {
        SharedNoise out{std::make_shared<const CloudNoise>(std::move(built)), ms, cached};
        held = out.noise;
        return out;
    }
};
NoiseStore& noise_store() { static NoiseStore s; return s; }

// a weather map, or the mean sunlight's plan of one, made by one background job from what `make` holds; dropped, it does not start
struct MapJob {
    double ms = 0;
    std::uint64_t key = 0;
    WeatherMap map;
    std::atomic<bool> done{false}, dropped{false};
    static std::shared_ptr<MapJob> start(std::string_view name, std::uint64_t key, std::function<WeatherMap()> make) {
        std::shared_ptr<MapJob> j = std::make_shared<MapJob>();
        j->key = key;
        jobs::JobDesc job;
        job.name = name;
        job.subsystem = "weather";
        job.background = true;
        job.fn = [j, make = std::move(make)] {
            if (j->dropped.load(std::memory_order_relaxed)) return;
            const jobs::BackgroundScope off_frame;
            const std::int64_t t0 = platform::monotonic_ns();
            j->map = make();
            j->ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
            j->done.store(true, std::memory_order_release);
        };
        jobs::run(std::move(job));
        return j;
    }
    static void drop(std::shared_ptr<MapJob>& job) {
        if (job != nullptr) job->dropped.store(true, std::memory_order_relaxed);
        job.reset();
    }
};
// the low tier's cloud relief from one background job
struct ReliefJob {
    std::vector<std::uint8_t> rgba;
    std::atomic<bool> done{false};
    static std::shared_ptr<ReliefJob> start() {
        std::shared_ptr<ReliefJob> j = std::make_shared<ReliefJob>();
        jobs::JobDesc job;
        job.name = "weather.layer_relief";
        job.subsystem = "weather";
        job.background = true;
        job.fn = [j] {
            const jobs::BackgroundScope off_frame;
            j->rgba = layer_relief();
            j->done.store(true, std::memory_order_release);
        };
        jobs::run(std::move(job));
        return j;
    }
};
std::string noise_directory(const NoiseStore& s) { return s.directory.empty() ? platform::join(platform::engine_cache_directory(), "derived") : s.directory; }
SharedNoise shared_noise() {
    NoiseStore& s = noise_store();
    const std::lock_guard<std::mutex> lock(s.m);
    std::shared_ptr<const CloudNoise> live = s.held.lock();
    if (const std::shared_ptr<CloudNoiseLoad> load = s.load.lock(); live == nullptr && load != nullptr && (live = load->noise(s.cached)) != nullptr) {
        s.ms = live->build_ms;
        s.held = live;
    }
    if (live != nullptr) return {std::move(live), s.ms, s.cached};
    const std::int64_t t0 = platform::monotonic_ns();
    const core::LoadWait load_wait("the clouds' noise");
    CloudNoise noise = load_cloud_noise(noise_directory(s), s.cached);
    s.ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    return s.keep(std::move(noise));
}
// the same without a wait: null until the background load `load` holds is done
std::shared_ptr<const CloudNoise> shared_noise(std::shared_ptr<CloudNoiseLoad>& load) {
    NoiseStore& s = noise_store();
    const std::lock_guard<std::mutex> lock(s.m);
    std::shared_ptr<const CloudNoise> live = s.held.lock();
    if (live == nullptr) {
        if (load == nullptr) load = s.load.lock();
        if (load == nullptr) { load = std::make_shared<CloudNoiseLoad>(noise_directory(s)); s.load = load; }
        live = s.holding ? nullptr : load->noise(s.cached);
        if (live == nullptr) return nullptr;
        s.ms = live->build_ms;
        s.held = live;
    }
    load.reset();
    return live;
}

// the march's own origin along an axis: the camera's spot snapped to the noises' period in double, so its numbers follow the camera alone and not
// where the render origin last moved; heights stay absolute
double march_origin(double eye) { return std::round(eye / kNoisePeriod) * kNoisePeriod; }
// clouds.slang's kDetailTurn over the plan, and a place's part within a tile
void turn_detail(double (&q)[2]) {
    const double x = 1.92 * q[0] - 2.05 * q[1];
    q[1] = 2.05 * q[0] + 1.92 * q[1];
    q[0] = x;
}
float tile_part(double v) { return static_cast<float>(v - std::floor(v)); }

// The raymarched cloud tier: a half resolution march (quarter at the Low tier) of the slab against the scene's depth, composited onto the camera colour.
class CloudFeature final : public rn::RendererFeature {
public:
    explicit CloudFeature(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) { active = false; }
    ~CloudFeature() override { release(); }
    [[nodiscard]] std::string_view name() const noexcept override { return "Weather Clouds"; }
    [[nodiscard]] bool wanted_by(const rn::RenderSettings& settings) const noexcept override { return settings.effects.clouds; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingSkybox; }
    void record(rn::FeatureFrame& f) override;
    // only a frame the clouds draw in (manual 38, "Clouds over the water")
    [[nodiscard]] bool composites_over_water(rn::FeatureFrame& f) override { return shared_->volumetric && !f.camera.camera.orthographic && ready(f.renderer); }
    [[nodiscard]] rn::PassDraw record_over_water(rn::FeatureFrame& f) override;
    [[nodiscard]] std::uint32_t still_frames() const noexcept override { return drew_ ? kCloudConvergedFrames : 1u; }
    void reset_history() noexcept override {
        ++shared_->cloud_resets;
        ++shared_->still_resets;
    }
    void bind_device(r::Device* dev) { device_ = dev; }
    void rest() noexcept override { free_history(); }
    void free_history() { if (history_w_ != 0 && device_ != nullptr) release_history(); }
    // the shadow map CloudShadowFeature prepares and records ahead of the scene's passes, the deck the source draws ahead of the bake
    void show_shadow(rn::Renderer& r);
    void record_shadow(rn::FeatureFrame& f);
    void advance_deck(rn::Renderer& r);
    void drop_shadow() {
        for (r::TextureHandle* t : {&shadow_, &shadow_last_}) {
            if (device_ != nullptr && t->valid()) device_->destroy(*t);
            *t = {};
        }
        shadow_size_ = shadow_rows_ = 0;
        shadow_whole_ = false;
        shadow_ran_.reset();
        shadow_fade_ = 1;
        shared_->shadow_read = false;
        count_shadow_bytes();
    }
    [[nodiscard]] std::uint64_t deck_key() const noexcept { return deck_key_; }  // what the deck the bake may read was drawn for, 0 without one
    [[nodiscard]] r::TextureHandle deck() const noexcept { return deck_[deck_front_]; }
    [[nodiscard]] float deck_ev100() const noexcept { return deck_ev_[deck_front_]; }
    [[nodiscard]] std::uint32_t deck_fade() const noexcept { return deck_turn_ ? kDeckBands : 0u; }
    void drop_deck() {
        for (r::TextureHandle& t : deck_) {
            if (device_ != nullptr && t.valid()) device_->destroy(t);
            t = {};
        }
        deck_key_ = deck_next_ = 0;
        count_shadow_bytes();
    }
    void drop_land() {
        if (device_ != nullptr && land_.valid()) device_->destroy(land_);
        land_ = {};
        land_state_ = r::ResourceState::Common;
        land_w_ = land_h_ = 0;
        land_key_ = 0;
        land_ran_.reset();
    }
    void drop_tiles() {
        for (const TileTable& t : tiles_.table) if (device_ != nullptr && t.texture.valid()) device_->destroy(t.texture);
        if (device_ != nullptr && tiles_.parts.texture.valid()) device_->destroy(tiles_.parts.texture);
        tiles_ = {};
        tiles_ran_.reset();
        tiles_graph_ = nullptr;
    }
    void count_shadow_bytes() {
        std::uint64_t bytes = 0;
        for (const r::TextureHandle t : {shadow_, shadow_last_}) bytes += t.valid() ? std::uint64_t{shadow_size_} * shadow_size_ * (shadow_layered_ ? 8u : 2u) : 0u;
        for (const r::TextureHandle t : deck_) bytes += t.valid() ? std::uint64_t{kDeckW} * kDeckH * 8u : 0u;
        shared_->shadow_bytes = bytes;
    }
    // A clear patch ends the samples. Leaving the volumetric tier also gives back the targets and noises.
    void drop(CloudTier tier) {
        frames_ = jitter_frame_ = 0;
        if (tier != CloudTier::Layer) drop_shadow();
        drop_deck();
        drop_tiles();
        drop_land();
        if (tier == CloudTier::Volumetric) return;
        free_history();
        if (device_ != nullptr) for (r::TextureHandle t : {noise_, detail_, cells_}) if (t.valid()) device_->destroy(t);
        noise_ = detail_ = cells_ = {};
        cpu_noise_.reset();
        shared_->cloud_noise_bytes = 0;
    }
    // the frame's: the pipelines asked for in a view that leaves the clouds out
    void ask(rn::Renderer& r, std::uint32_t samples, bool motion) { if (ready(r)) (void)composite_pipeline(r.device(), samples, motion); }
    // the census': made on its thread, in a feature no frame draws with
    void warm(r::Device& dev, std::uint32_t samples, bool motion = false) {
        device_ = &dev;
        if (make(dev)) (void)composite_pipeline(dev, samples, motion);
    }
    void warm_forms(r::Device& dev) { for (std::size_t i = 0; i < forms_.size(); ++i) if (!forms_[i].tried) build_form(dev, i); }
    void warm_layer_shadow(r::Device& dev) { if (rn::Renderer::cloud_shadow_capable(dev) && !layer_shadow_pipeline_.valid()) build_layer_shadow(dev); }
    // the pipelines and, but for the field form, the noises stand; the process's noise must be there already, else this reads or builds it
    // `noise` false: the process's noise is still on its way, only the pipelines are asked for
    [[nodiscard]] bool can_draw(rn::Renderer& r, bool noise = true) {
        const bool pipelines = ready(r);
        return noise && pipelines && (shared_->cloud_field || noise_ready(r.device()));
    }
    // what they need did not build: they never come
    [[nodiscard]] bool failed() const noexcept { return (build_.done() && !ok_) || (!shared_->cloud_field && noise_failed_); }
private:
    // a build's own thread runs this and the build_ functions: the frame reads nothing they write before that build is done
    bool make(r::Device& dev);
    // the layer tier's shadow map alone, whose frames need no other pipeline of the clouds
    void build_layer_shadow(r::Device& dev);
    bool layer_ready(rn::Renderer& r) {
        r::Device* dev = device_ = &r.device();
        if (!layer_build_.ready(*dev, [this, dev] { build_layer_shadow(*dev); })) {
            if (!r.whole_frames()) { shared_->pipeline_waits = true; return false; }
            const core::LoadWait load_wait("the pipeline of the cloud layer's shadow");
            layer_build_.wait();
        }
        return layer_build_.done() && layer_shadow_pipeline_.valid();
    }
    // off the frame the first build, with the composite of every sample count, runs on the lazy pipelines' worker: clouds come with a later frame
    bool ready(rn::Renderer& r) {
        r::Device* dev = device_ = &r.device();
        const auto build = [this, dev] {
            // on the worker every sample count's composite, so no later frame makes one; on the frame only the build, as before
            if (make(*dev) && r::lazy_pipelines_off_frame(*dev)) {
                for (const std::uint32_t s : {1u, 2u, 4u, 8u}) if (r::supported_samples(dev->capabilities(), s) == s) (void)composite_pipeline(*dev, s, false);
                if (rn::temporal_capable(dev->capabilities())) (void)composite_pipeline(*dev, 1, true);
            }
        };
        if (build_.ready(*dev, build)) return ok_;
        if (!r.whole_frames()) return false;
        const core::LoadWait load_wait("the clouds' pipelines");
        build_.wait();
        return build_.done() && ok_;
    }
    // the march and the shadow map without what the frame's sky has none of; until they are made the whole form draws the same picture
    struct MarchForm { Shader march_fs, shadow_fs; r::PipelineHandle march, shadow; bool tried = false; r::OffFrameBuild build; };
    void build_form(r::Device& dev, std::size_t index);
    r::PipelineHandle march_pipeline(r::Device& dev, const Shader& shader, const char* name, bool groups) const;
    bool drawn_march(r::Device& dev);  // the tests' comparison, made when it is asked for
    const MarchForm* march_form(rn::Renderer& r);  // null: the whole form
    // `motion`: the form of a frame of the temporal method, which blends the clouds' own motion into the motion target
    r::PipelineHandle composite_pipeline(r::Device& dev, std::uint32_t samples, bool motion);
    // the composite over the water inside forward-transparent: that pass's targets, target 0 alone written; none until the lazy pipelines'
    // worker has made it, but in a whole frame
    r::PipelineHandle over_water_pipeline(rn::Renderer& r, const rn::PassTargets& targets);
    // what the composite reads; a frame that composites over the water keeps it for that draw
    struct Composite {
        const rg::Graph* graph = nullptr;
        std::uint64_t declaration = 0;
        r::PipelineHandle pipeline, over_water;
        rg::BufferId params;
        rg::TextureId scene_depth, clouds, depth, aux, water, motion;
        std::uint32_t point = 0, slot = 0, over_water_slot = 0, width = 0, height = 0;
        float exposure = 1;
    };
    static void draw_composite(r::Device& dev, rg::PassContext& ctx, const Composite& c, r::PipelineHandle pipeline, std::uint32_t side);
    bool noise_ready(r::Device& dev);
    // where a stage of the clouds looks from: the axes, the place (absolute, across in double), the half field's tangents, the planes
    struct MarchView { Basis axes; double x = 0, z = 0; float scene_y = 0; float tan_x = 1, tan_y = 1, near_plane = 0.1f, far_plane = 1000; std::uint32_t height = 1; };
    static MarchView march_view(const rn::FeatureFrame& f);
    // `drift` in the place of the sky's own, where a pass works for another moment
    void base_params(const MarchView& v, std::uint32_t span, float light_turn, CloudParams& p, const double* drift = nullptr) const;
    // the textures outside the graph that the march, the shadow map and the sky deck read: their places in the push, what a texture slots device declares
    struct MarchInputs { CloudPush push; std::vector<r::TextureHandle> slot_reads; std::array<r::TextureHandle, 7> named{}; };
    MarchInputs march_inputs(rn::Renderer& r) const;
    // a pass of `graph` after the land was worked out in it reads that in the ground's place
    void read_land(const rg::Graph& graph, rg::PassDesc& pass, MarchInputs& in) const;
    // clouds.slang's textures bound by name on WebGPU, in MarchInputs::named's order (manual 07, "Pass textures"); no other target declares them
    using NamedSlots = std::array<std::uint32_t, 7>;
    static NamedSlots named_slots(const Shader& fs) { return {fs.slot("gPassCloudMap"), fs.slot("gPassCloudMean"), fs.slot("gPassCloudCells"), fs.slot("gPassCloudNoise"), fs.slot("gPassCloudDetail"), fs.slot("gPassCloudPlaces"), fs.slot("gPassCloudGround")}; }
    static void bind_named(r::CommandList& list, const NamedSlots& slots, const MarchInputs& in) {
        for (std::size_t i = 0; i < slots.size(); ++i) if (slots[i] != r::kNoParameterSlot && in.named[i].valid()) list.set_parameter_texture(r::BindingKind::Texture, slots[i], in.named[i], r::TextureRange{});
    }
    struct RowsPass { const char* name; rg::TextureId target; rg::BufferId params; r::PipelineHandle pipeline; const Shader* fragment; std::uint32_t width, height, first, rows; bool fresh; std::shared_ptr<std::atomic<bool>> ran = {}; rg::TextureId parts = {}; std::uint32_t parts_index = 0; };
    void draw_rows(rn::Renderer& r, rg::Graph& graph, const RowsPass& d);
    // what the land makes of the sky at a place, worked out once for the march, the shadow map and the sky deck (clouds.slang, fsLand)
    void draw_land(rn::Renderer& r, rg::Graph& graph, const MarchView& v);
    // the heights the clouds take per tile of the weather map, and from them where along a view's rays clouds can be (clouds.slang, fsTileParts, fsTiles, fsSpans)
    void draw_tiles(rn::Renderer& r, rg::Graph& graph, const MarchView& v, CloudParams& p);
    [[nodiscard]] rg::TextureId draw_spans(rn::Renderer& r, rg::Graph& graph, const CloudParams& p, rg::BufferId params);
    void plan_shadow(rn::Renderer& r);
    void plan_layer_shadow(bool moves, float height);
    void release_history() {
        shared_->cloud_history_bytes = 0;
        for (int k = 0; k < 2; ++k) {
            if (history_[k].valid()) device_->destroy(history_[k]);
            if (aux_[k].valid()) device_->destroy(aux_[k]);
            history_[k] = {};
            aux_[k] = {};
        }
        history_w_ = history_h_ = 0;
    }
    void release() {
        for (r::OffFrameBuild* b : {&build_, &layer_build_}) b->reset();
        if (device_ == nullptr) return;
        for (MarchForm& m : forms_) {
            m.build.reset();
            for (r::PipelineHandle* p : {&m.march, &m.shadow}) {
                if (p->valid()) device_->destroy(*p);
                *p = {};
            }
            m.tried = false;
        }
        for (r::PipelineHandle p : {march_pipeline_, drawn_pipeline_, field_pipeline_, history_pipeline_, shadow_pipeline_, shadow_layered_pipeline_, deck_pipeline_, layer_shadow_pipeline_}) if (p.valid()) device_->destroy(p);
        end_upload(true);
        drop_shadow();
        drop_deck();
        drop_tiles();
        for (r::PipelineHandle* const pipe : {&tile_parts_pipeline_, &tiles_pipeline_, &spans_pipeline_}) {
            if (pipe->valid()) device_->destroy(*pipe);
            *pipe = {};
        }
        drop_land();
        if (land_pipeline_.valid()) device_->destroy(land_pipeline_);
        land_pipeline_ = {};
        for (r::TextureHandle t : {noise_, detail_, cells_}) if (t.valid()) device_->destroy(t);
        noise_ = detail_ = cells_ = {};
        if (tile_sampler_.valid()) device_->destroy(tile_sampler_);
        tile_sampler_ = {};
        for (auto& [k, p] : composite_pipelines_) if (p.valid()) device_->destroy(p);
        for (auto& [k, p] : over_water_pipelines_) p->release();
        march_pipeline_ = drawn_pipeline_ = field_pipeline_ = history_pipeline_ = shadow_pipeline_ = shadow_layered_pipeline_ = deck_pipeline_ = layer_shadow_pipeline_ = {};
        composite_pipelines_.clear();
        over_water_pipelines_.clear();
        if (deck_graph_) deck_graph_->release();
        release_history();
    }
    // a new history on a new size, seed, debug view or resolution, a reset, a frame without it or a sun jump; the clamp carries the look
    bool keep_history(const Shared& s, std::uint32_t w2, std::uint32_t h2, std::uint32_t frame_index, bool shafts);
    std::shared_ptr<Shared> shared_;
    r::Device* device_ = nullptr;  // the frame's: no build writes it
    bool tried_ = false, ok_ = false, drew_ = false;
    bool noise_failed_ = false;  // the device took no noise: not asked again every frame
    Shader vs_, march_fs_, drawn_fs_, field_fs_, history_fs_, composite_fs_, over_water_fs_, composite_motion_fs_, shadow_fs_, deck_fs_, land_fs_, tile_parts_fs_, tiles_fs_, spans_fs_, layer_vs_, layer_shadow_fs_;
    r::PipelineHandle march_pipeline_, drawn_pipeline_, field_pipeline_, history_pipeline_, shadow_pipeline_, shadow_layered_pipeline_, deck_pipeline_, land_pipeline_, tile_parts_pipeline_, tiles_pipeline_, spans_pipeline_, layer_shadow_pipeline_;
    r::TextureHandle land_;
    r::ResourceState land_state_ = r::ResourceState::Common;
    std::uint32_t land_w_ = 0, land_h_ = 0;
    std::uint64_t land_key_ = 0;  // what it was drawn for, 0 without a drawing
    std::shared_ptr<std::atomic<bool>> land_ran_;
    // a table of the clouds' tiles: what it was drawn for (0 without a drawing), its map's corner and the drift it was drawn at
    struct TileTable {
        r::TextureHandle texture;
        r::ResourceState state = r::ResourceState::Common;
        std::uint64_t sky = 0;
        double map[2] = {0, 0}, drift[2] = {0, 0};
    };
    // the table the march reads, the one that is drawn behind it, and that one's parts, drawn up to their row `next`
    struct TileTables { TileTable table[2], parts; std::uint32_t shown = 0, next = kTileParts; } tiles_, tiles_before_;
    CloudParams tiles_params_{};
    std::shared_ptr<std::atomic<bool>> tiles_ran_;
    rg::TextureId tiles_id_;
    const rg::Graph* tiles_graph_ = nullptr;
    std::uint64_t tiles_declaration_ = 0;
    r::ResourceState land_before_ = r::ResourceState::Common;
    // the graph it was last drawn in, whose passes declare that they read it
    rg::TextureId land_id_;
    const rg::Graph* land_graph_ = nullptr;
    std::uint64_t land_declaration_ = 0;
    [[nodiscard]] bool land_in(const rg::Graph& graph) const { return land_.valid() && land_graph_ == &graph && land_declaration_ == graph.declaration(); }
    // the shadow map: what it is centred on (absolute) and drawn along, the rows this frame's camera draws before its passes read it
    r::TextureHandle shadow_;
    r::ResourceState shadow_state_ = r::ResourceState::Common;
    double shadow_centre_[2] = {0, 0};
    float shadow_sun_[3] = {0, 1, 0};
    std::uint32_t shadow_size_ = 0, shadow_band_ = 0, shadow_first_ = 0, shadow_rows_ = 0;
    bool shadow_whole_ = false;  // it holds a whole drawing
    std::shared_ptr<std::atomic<bool>> shadow_ran_;  // whether the rows recorded last were drawn: a dropped graph draws none
    r::ResourceState shadow_before_ = r::ResourceState::Common;
    double shadow_drift_[2] = {0, 0};  // the drift it was last drawn at
    double shadow_flat_[2] = {0, 0};   // the Flat world's origin both are told from
    // while a map whose middle moved fades in: the one before it and its middle on the clouds (absolute plus the drift), the new one's share
    r::TextureHandle shadow_last_;
    r::ResourceState shadow_last_state_ = r::ResourceState::Common;
    double shadow_last_centre_[2] = {0, 0}, shadow_fade_ = 1;
    double shadow_seconds_ = 0, shadow_spot_[2] = {0, 0};  // the last plan's time and the camera's place on the clouds
    std::uint32_t shadow_stood_ = 0;                       // the plans in a row at that time
    std::uint32_t shadow_resets_ = 0;
    std::uint64_t shadow_world_ = 0;
    [[nodiscard]] r::TextureHandle shadow_target(r::Device& dev, const char* name) const;
    bool keep_last_shadow(r::Device& dev);
    // the layer tier's map holds the plan the wind carries: shadow_centre_ is a point of that plan, and it is drawn again for another key
    bool shadow_layer_ = false, shadow_layered_ = false;  // the layer tier's; with the depth's heights and the second layer's beside it
    float shadow_base_ = 0;  // the shell's base the last rows were drawn from
    std::uint64_t layer_key_ = 0;
    float layer_under_ = 0;  // m the layer stood over the ground its shadow map was drawn from
    float layer_lean_[2] = {0, 0};  // m its shadow lay off the light's straight way in x and z
    // the deck the bake reads and the one in flight, its next band, the keys of both, the EV100 and the spot each was drawn for
    r::TextureHandle deck_[2];
    r::ResourceState deck_state_[2] = {r::ResourceState::Common, r::ResourceState::Common};
    std::uint32_t deck_front_ = 0, deck_band_ = 0;
    std::uint64_t deck_key_ = 0, deck_next_ = 0;
    float deck_ev_[2] = {15, 15};
    float deck_sun_[2][3]{};
    bool deck_turn_ = false;
    double deck_from_[3] = {0, 0, 0};
    std::unique_ptr<rg::Graph> deck_graph_;  // the deck's own, ahead of the frame's bake
    r::TextureHandle noise_, detail_, cells_;  // cells_: the closed deck's cells from the shape noise (manual 38, "The closed deck")
    r::SamplerHandle tile_sampler_;  // linear and repeating: what a texture slots device reads the noises with
    std::shared_ptr<const CloudNoise> cpu_noise_;  // the process's noises while this feature draws
    r::CommandList* upload_ = nullptr;               // the noises' copies until the GPU has run them
    std::uint64_t upload_value_ = 0;
    void end_upload(bool now) {
        if (upload_ == nullptr || (!now && device_->completed_value(r::QueueType::Graphics) < upload_value_)) return;
        device_->destroy_command_list(upload_);
        upload_ = nullptr;
    }
    float fibre_mean_ = 0;                           // a cirrus fibre's mean over the detail noise
    std::unordered_map<std::uint32_t, r::PipelineHandle> composite_pipelines_;
    std::vector<std::pair<std::array<std::uint32_t, 6>, std::unique_ptr<r::LazyPipeline>>> over_water_pipelines_;  // by samples, count, formats
    std::deque<std::string> names_;
    // the accumulated clouds and their scene distance and frame count, last frame's and this one's
    r::TextureHandle history_[2], aux_[2];
    r::ResourceState history_state_[2] = {r::ResourceState::Common, r::ResourceState::Common}, aux_state_[2] = {r::ResourceState::Common, r::ResourceState::Common};
    std::uint32_t history_w_ = 0, history_h_ = 0, current_ = 0, frames_ = 0, jitter_frame_ = 0, resets_seen_ = 0, last_frame_ = 0;
    std::array<std::uint32_t, 8> key_{};
    float history_ev100_[2] = {15, 15};  // the EV100 of the display units each history holds
    double last_drift_[2] = {0, 0};
    float last_sun_[3] = {0, 1, 0};
    bool light_turned_ = false;
    bool last_keep_ = false;          // the frame camera's last frame kept its history: a reference-offset frame reads it so
    double drift_then_[2] = {0, 0};   // last_drift_ before that frame's update
    Composite over_water_{};          // the composite over the water of the frame being recorded
    std::array<MarchForm, std::size(kMarchForms)> forms_;
    r::OffFrameBuild layer_build_, build_;  // last, with the forms': destroyed first, so a build the worker runs ends before the members it fills
};

r::TextureHandle cloud_target(r::Device& dev, std::uint32_t width, std::uint32_t height, r::Format format, const char* name) {
    r::TextureDesc d;
    d.width = width;
    d.height = height;
    d.format = format;
    d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    d.name = name;
    return dev.create_texture(d);
}

// The clouds' shadow map ahead of the scene: prepare names it for the camera block, record draws its rows before the passes that light
class CloudShadowFeature final : public rn::RendererFeature {
public:
    explicit CloudShadowFeature(CloudFeature* clouds) : clouds_(clouds) { active = false; }
    [[nodiscard]] std::string_view name() const noexcept override { return "Weather Cloud Shadows"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingShadows; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void prepare(rn::Renderer& renderer, const rn::RenderSettings& settings) override { (void)settings; clouds_->show_shadow(renderer); }
    void record(rn::FeatureFrame& f) override { clouds_->record_shadow(f); }
    void follow(CloudFeature* clouds) noexcept { clouds_ = clouds; }
private:
    CloudFeature* clouds_;
};

bool CloudFeature::keep_history(const Shared& s, std::uint32_t w2, std::uint32_t h2, std::uint32_t frame_index, bool shafts) {
    // the exposure is not in it: the history pass brings the old display units to this frame's, over as many stops as half floats carry
    const std::array<std::uint32_t, 8> key = {s.seed, static_cast<std::uint32_t>(s.cloud_debug), s.cloud_span, w2, h2, s.cloud_history_span,
                                             static_cast<std::uint32_t>(s.cloud_shading) | (s.cloud_field ? 256u : 0u), shafts ? 1u : 0u};
    const float turn = s.sun_direction[0] * last_sun_[0] + s.sun_direction[1] * last_sun_[1] + s.sun_direction[2] * last_sun_[2];
    const bool keep = frames_ > 0 && key == key_ && resets_seen_ == s.cloud_resets && frame_index == last_frame_ + 1u && turn > 0.99985f &&  // within a degree a frame
                      std::fabs(s.cloud_ev100 - history_ev100_[current_]) <= kHistoryStops;
    key_ = key;
    last_frame_ = frame_index;
    resets_seen_ = s.cloud_resets;
    light_turned_ = !std::equal(last_sun_, last_sun_ + 3, s.sun_direction);
    for (int k = 0; k < 3; ++k) last_sun_[k] = s.sun_direction[k];
    return keep;
}

bool CloudFeature::make(r::Device& dev) {
    if (tried_) return ok_;
    tried_ = true;
    std::string error;
    const WeatherStage march = march_stage(dev);
    if (!compile(dev, "clouds.slang", "vsMain", shaders::Stage::Vertex, vs_, error) || !compile(dev, march.file, march.entry, march.stage, march_fs_, error) ||
        !compile(dev, "clouds.slang", "fsMarchField", shaders::Stage::Fragment, field_fs_, error) ||
        !compile(dev, "clouds.slang", "fsHistory", shaders::Stage::Fragment, history_fs_, error) || !compile(dev, "clouds.slang", "fsComposite", shaders::Stage::Fragment, composite_fs_, error) ||
        !compile(dev, "clouds.slang", "fsCompositeOverWater", shaders::Stage::Fragment, over_water_fs_, error) ||
        !compile(dev, "clouds.slang", "fsShadowMap", shaders::Stage::Fragment, shadow_fs_, error) || !compile(dev, "clouds.slang", "fsSkyDeck", shaders::Stage::Fragment, deck_fs_, error) || !compile(dev, "clouds.slang", "fsLand", shaders::Stage::Fragment, land_fs_, error)) {
        core::emit(core::Severity::Error, "weather", "the volumetric clouds' shaders did not build: " + error);
        return false;
    }
    // without the motion form the clouds draw their colour alone
    if (rn::temporal_capable(dev.capabilities()) && !compile(dev, kCloudMotionStage.file, kCloudMotionStage.entry, kCloudMotionStage.stage, composite_motion_fs_, error)) {
        core::emit(core::Severity::Error, "weather", "the clouds' motion form did not build: " + error);
        composite_motion_fs_ = Shader{};
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs_.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 2;
    pd.color_formats[0] = r::Format::RGBA16Float;
    pd.color_formats[1] = r::Format::RG32Float;
    march_pipeline_ = march_pipeline(dev, march_fs_, "weather-clouds-march", march_in_groups(dev));
    pd.fragment = field_fs_.object.get();
    pd.name = "weather-clouds-march-field";
    field_pipeline_ = dev.create_graphics_pipeline(pd);
    pd.fragment = history_fs_.object.get();
    pd.color_formats[1] = r::Format::RG16Float;
    pd.name = "weather-clouds-history";
    history_pipeline_ = dev.create_graphics_pipeline(pd);
    pd.fragment = deck_fs_.object.get();
    pd.color_count = 1;
    pd.name = "weather-clouds-sky-deck";
    deck_pipeline_ = dev.create_graphics_pipeline(pd);
    pd.fragment = land_fs_.object.get();
    pd.name = "weather-clouds-land";
    land_pipeline_ = dev.create_graphics_pipeline(pd);
    // the spans need a texture slot more than the march has where textures are bound by slots
    if (dev.capabilities().binding != r::BindingModel::TextureSlots) {
        if (!compile(dev, "clouds.slang", "fsTileParts", shaders::Stage::Fragment, tile_parts_fs_, error) || !compile(dev, "clouds.slang", "fsTiles", shaders::Stage::Fragment, tiles_fs_, error) ||
            !compile(dev, "clouds.slang", "fsSpans", shaders::Stage::Fragment, spans_fs_, error)) {
            core::emit(core::Severity::Error, "weather", error);
            return false;
        }
        pd.fragment = tile_parts_fs_.object.get();
        pd.name = "weather-clouds-tile-parts";
        tile_parts_pipeline_ = dev.create_graphics_pipeline(pd);
        pd.fragment = tiles_fs_.object.get();
        pd.name = "weather-clouds-tiles";
        tiles_pipeline_ = dev.create_graphics_pipeline(pd);
        pd.fragment = spans_fs_.object.get();
        pd.name = "weather-clouds-spans";
        spans_pipeline_ = dev.create_graphics_pipeline(pd);
    }
    const bool shadowed = rn::Renderer::cloud_shadow_capable(dev);
    if (shadowed) {
        pd.fragment = shadow_fs_.object.get();
        pd.color_formats[0] = r::Format::R16Float;
        pd.name = "weather-clouds-shadow-map";
        shadow_pipeline_ = dev.create_graphics_pipeline(pd);
        pd.color_formats[0] = r::Format::RGBA16Float;
        pd.name = "weather-clouds-shadow-map-layers";
        shadow_layered_pipeline_ = dev.create_graphics_pipeline(pd);
    }
    if (!march_pipeline_.valid() || !field_pipeline_.valid() || !history_pipeline_.valid() || !deck_pipeline_.valid() || !land_pipeline_.valid() || (shadowed && (!shadow_pipeline_.valid() || !shadow_layered_pipeline_.valid()))) { core::emit(core::Severity::Error, "weather", "the cloud march pipelines did not build"); return false; }
    ok_ = true;
    return true;
}

bool CloudFeature::drawn_march(r::Device& dev) {
    if (!shared_->cloud_drawn_march || shared_->cloud_field || !march_in_groups(dev)) return false;
    if (drawn_pipeline_.valid()) return true;
    const core::LoadWait load_wait("the drawn cloud march");
    std::string error;
    if (compile(dev, "clouds.slang", "fsMarch", shaders::Stage::Fragment, drawn_fs_, error)) drawn_pipeline_ = march_pipeline(dev, drawn_fs_, "weather-clouds-march-drawn", false);
    if (!drawn_pipeline_.valid()) core::emit(core::Severity::Error, "weather", "the drawn cloud march did not build, the groups run: " + error);
    return drawn_pipeline_.valid();
}

r::PipelineHandle CloudFeature::march_pipeline(r::Device& dev, const Shader& shader, const char* name, bool groups) const {
    if (groups) {
        r::ComputePipelineDesc cd;
        cd.compute = shader.object.get();
        cd.name = name;
        return dev.create_compute_pipeline(cd);
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs_.object.get();
    pd.fragment = shader.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 2;
    pd.color_formats[0] = r::Format::RGBA16Float;
    pd.color_formats[1] = r::Format::RG32Float;
    pd.name = name;
    return dev.create_graphics_pipeline(pd);
}

void CloudFeature::build_form(r::Device& dev, std::size_t index) {
    MarchForm& m = forms_[index];
    const auto& form = kMarchForms[index];
    m.tried = true;
    std::string error;
    const WeatherStage march = march_stage(dev);
    if (!compile(dev, march.file, march.entry, march.stage, m.march_fs, error, form.defines) || !compile(dev, "clouds.slang", "fsShadowMap", shaders::Stage::Fragment, m.shadow_fs, error, form.defines)) {
        core::emit(core::Severity::Error, "weather", "a form of the cloud march did not build, the whole one draws: " + error);
        return;
    }
    if (rn::Renderer::cloud_shadow_capable(dev)) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs_.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.fragment = m.shadow_fs.object.get();
        pd.color_count = 1;
        pd.color_formats[0] = index == 0 ? r::Format::RGBA16Float : r::Format::R16Float;
        pd.name = form.shadow;
        m.shadow = dev.create_graphics_pipeline(pd);
    }
    m.march = march_pipeline(dev, m.march_fs, form.march, march_in_groups(dev));
    if (!m.march.valid()) core::emit(core::Severity::Error, "weather", "a pipeline of the cloud march did not build, the whole one draws");
}

const CloudFeature::MarchForm* CloudFeature::march_form(rn::Renderer& r) {
    const Shared& s = *shared_;
    shared_->march_form = 0;
    if (s.second || s.cloud_field || s.cloud_whole_form || s.cloud_drawn_march || s.cloud_debug >= CloudDebug::Steps) return nullptr;  // the whole form alone counts
    const std::size_t index = s.layered() ? 0 : 1;
    MarchForm& m = forms_[index];
    r::Device* dev = &r.device();
    if (!m.build.ready(*dev, [this, dev, index] { if (!forms_[index].tried) build_form(*dev, index); })) {
        if (!r.whole_frames()) return nullptr;
        const core::LoadWait load_wait("a form of the cloud march");
        m.build.wait();
    }
    if (!m.build.done() || !m.march.valid()) return nullptr;
    shared_->march_form = static_cast<std::uint32_t>(index) + 1u;
    return &m;
}

void CloudFeature::build_layer_shadow(r::Device& dev) {
    std::string error;
    if (!compile(dev, "clouds.slang", "vsMain", shaders::Stage::Vertex, layer_vs_, error) || !compile(dev, "clouds.slang", "fsLayerShadowMap", shaders::Stage::Fragment, layer_shadow_fs_, error)) {
        core::emit(core::Severity::Error, "weather", "the cloud layer's shadow map did not build: " + error);
        return;
    }
    r::GraphicsPipelineDesc pd;
    pd.vertex = layer_vs_.object.get();
    pd.fragment = layer_shadow_fs_.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 1;
    pd.color_formats[0] = r::Format::R16Float;
    pd.name = "weather-layer-shadow-map";
    layer_shadow_pipeline_ = dev.create_graphics_pipeline(pd);
    if (!layer_shadow_pipeline_.valid()) core::emit(core::Severity::Error, "weather", "the cloud layer's shadow map pipeline did not build");
}

// the baked noises, once per process while a feature draws and once per device (manual 38, "The shape noise"); Off frees them (drop)
bool CloudFeature::noise_ready(r::Device& dev) {
    if (noise_.valid() && cpu_noise_ != nullptr) return true;
    if (noise_failed_) return false;
    device_ = &dev;
    const std::int64_t t0 = platform::monotonic_ns();
    const SharedNoise shared = shared_noise();
    cpu_noise_ = shared.noise;
    fibre_mean_ = cpu_noise_->fibre;
    r::TextureDesc nd;
    nd.type = r::TextureType::Texture3D;
    nd.format = r::Format::RGBA8Unorm;
    nd.width = nd.height = nd.depth = CloudNoise::kSize;
    nd.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    nd.name = "weather-cloud-noise";
    noise_ = dev.create_texture(nd);
    nd.width = nd.height = nd.depth = CloudNoise::kDetailSize;
    nd.name = "weather-cloud-detail";
    detail_ = dev.create_texture(nd);
    nd.type = r::TextureType::Texture2D;
    nd.width = nd.height = kDeckSize;
    nd.depth = 1;
    nd.name = "weather-cloud-deck-cells";
    cells_ = dev.create_texture(nd);
    bool made = noise_.valid() && detail_.valid() && cells_.valid();
    if (made) {
        // the copies run ahead of the frame's own lists on the same queue, so no frame waits for them
        end_upload(true);
        upload_ = dev.create_command_list(r::QueueType::Graphics, "weather-cloud-noise-upload");
        upload_->begin();
        const r::BufferHandle staging[] = {upload_texels(dev, *upload_, noise_, CloudNoise::kSize, CloudNoise::kSize, 4, shared.noise->rgba),
                                           upload_texels(dev, *upload_, detail_, CloudNoise::kDetailSize, CloudNoise::kDetailSize, 4, shared.noise->detail),
                                           upload_texels(dev, *upload_, cells_, kDeckSize, 1, 4, shared.noise->cells)};
        upload_->end();
        r::CommandList* lists[] = {upload_};
        upload_value_ = dev.submit(r::QueueType::Graphics, lists);
        for (const r::BufferHandle b : staging) {
            made = made && b.valid();
            if (b.valid()) dev.destroy(b);
        }
    }
    if (made && dev.capabilities().binding == r::BindingModel::TextureSlots) {  // such a device samples a table texture by the sampler set for it, clamped without one
        r::SamplerDesc sd;
        sd.min = sd.mag = r::Filter::Linear;
        sd.mip = r::Filter::Nearest;
        sd.u = sd.v = sd.w = r::AddressMode::Repeat;
        sd.name = "weather-cloud-noise";
        if (!tile_sampler_.valid()) tile_sampler_ = dev.create_sampler(sd);
        for (const r::TextureHandle t : {noise_, detail_, cells_}) dev.set_table_sampler(dev.bindless_index(t), tile_sampler_);
    }
    if (!made) {
        core::emit(core::Severity::Error, "weather", "the cloud noises did not upload");
        for (r::TextureHandle t : {noise_, detail_, cells_}) if (t.valid()) dev.destroy(t);
        noise_ = detail_ = cells_ = {};
        cpu_noise_.reset();
        noise_failed_ = true;
        return false;
    }
    // the process's read or build, which the means' table may have asked for first, and this device's upload
    shared_->cloud_noise_ms = shared.ms + static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    shared_->cloud_noise_cached = shared.cached;
    shared_->cloud_noise_bytes = (std::uint64_t{CloudNoise::kSize} * CloudNoise::kSize * CloudNoise::kSize + std::uint64_t{CloudNoise::kDetailSize} * CloudNoise::kDetailSize * CloudNoise::kDetailSize) * 4u + std::uint64_t{kDeckSize} * kDeckSize * 4u;
    return true;
}

r::PipelineHandle CloudFeature::composite_pipeline(r::Device& dev, std::uint32_t samples, bool motion) {
    if (motion && composite_motion_fs_.object == nullptr) return {};
    r::PipelineHandle& composite = composite_pipelines_[samples | (motion ? 0x100u : 0u)];
    if (!composite.valid()) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs_.object.get();
        pd.fragment = motion ? composite_motion_fs_.object.get() : composite_fs_.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA16Float;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = r::BlendFactor::One;
        pd.blend[0].dst_color = r::BlendFactor::SrcAlpha;
        pd.blend[0].src_alpha = r::BlendFactor::Zero;
        pd.blend[0].dst_alpha = r::BlendFactor::One;
        if (motion) {
            pd.color_count = 2;
            pd.color_formats[1] = rn::Renderer::motion_format(1);
            // the clouds' motion over that of what lies behind by their opacity; the marker and the reactive value stay
            pd.blend[1].enabled = true;
            pd.blend[1].src_color = r::BlendFactor::SrcAlpha;
            pd.blend[1].dst_color = r::BlendFactor::OneMinusSrcAlpha;
            pd.blend[1].write_mask = 3;
        }
        pd.samples = samples;
        pd.name = motion ? "weather-clouds-composite-motion" : "weather-clouds-composite";
        composite = dev.create_graphics_pipeline(pd);
        if (!composite.valid()) core::emit(core::Severity::Error, "weather", "the cloud composite pipeline did not build");
    }
    return composite;
}

r::PipelineHandle CloudFeature::over_water_pipeline(rn::Renderer& r, const rn::PassTargets& t) {
    if (t.count == 0 || t.count > 3) return {};
    const auto take = [&](const r::LazyPipeline& p) {
        if (r.whole_frames() || p.ready_off_frame()) return p.get();
        shared_->pipeline_waits = shared_->pipeline_waits || !p.failed();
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
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = r::BlendFactor::One;
    pd.blend[0].dst_color = r::BlendFactor::SrcAlpha;
    pd.blend[0].src_alpha = r::BlendFactor::Zero;
    pd.blend[0].dst_alpha = r::BlendFactor::One;
    for (std::uint32_t k = 1; k < t.count; ++k) pd.blend[k].write_mask = 0;
    pd.depth_format = t.depth;
    pd.depth.test = true;
    pd.depth.compare = rn::camera_depth(r.device()).nearer_equal();
    pd.depth.write = false;
    pd.samples = t.samples;
    pd.name = "weather-clouds-over-water";
    r::LazyPipeline& p = *over_water_pipelines_.emplace_back(key, std::make_unique<r::LazyPipeline>()).second;
    p.describe(r.device(), pd);
    return take(p);
}

CloudFeature::MarchView CloudFeature::march_view(const rn::FeatureFrame& f) {
    const schema::Vec3& ro = f.renderer.render_origin();
    MarchView v;
    v.axes = world_basis(f.camera.world, ro);
    v.axes.position.y = static_cast<float>(static_cast<double>(f.camera.world.m[13]) + f.renderer.world_origin_double().y);
    v.scene_y = static_cast<float>(f.renderer.scene_origin_flat().y);
    v.x = static_cast<double>(ro.x) + static_cast<double>(f.camera.world.m[12]);
    v.z = static_cast<double>(ro.z) + static_cast<double>(f.camera.world.m[14]);
    v.tan_x = 1.0f / std::max(f.projection.m[0], 1e-4f);
    v.tan_y = 1.0f / std::max(f.projection.m[5], 1e-4f);
    v.near_plane = f.camera.camera.near_plane;
    v.far_plane = f.camera.camera.far_plane;
    v.height = f.height;
    return v;
}

// what a stage of the clouds reads from a view: its place in the march's frame, the clouds, their light and the air; `span` pixels per march
// texel, `light_turn` the light march's jitter; the pass's target, the history and the sampled pixels stay the caller's
void CloudFeature::base_params(const MarchView& v, std::uint32_t span, float light_turn, CloudParams& p, const double* drift) const {
    const Shared& s = *shared_;
    const Basis& cam = v.axes;
    const double cx = s.cloud_field ? 0.0 : march_origin(v.x), cz = s.cloud_field ? 0.0 : march_origin(v.z);
    const float tan_x = v.tan_x, tan_y = v.tan_y;
    set4(p.camera, static_cast<float>(v.x - cx), cam.position.y, static_cast<float>(v.z - cz), v.near_plane);
    set4(p.right, cam.right.x * tan_x, cam.right.y * tan_x, cam.right.z * tan_x, v.far_plane);
    set4(p.up, cam.up.x * tan_y, cam.up.y * tan_y, cam.up.z * tan_y, 0);
    set4(p.forward, cam.forward.x, cam.forward.y, cam.forward.z, 0);
    set4(p.sun_dir, s.sun_direction[0], s.sun_direction[1], s.sun_direction[2], 1);
    set4(p.sun_irradiance, s.sun_irradiance[0], s.sun_irradiance[1], s.sun_irradiance[2], 0);
    set4(p.ambient_top, s.ambient_top[0], s.ambient_top[1], s.ambient_top[2], 0);
    set4(p.ambient_low, s.ambient_low[0], s.ambient_low[1], s.ambient_low[2], 0);
    set4(p.sky_sun, s.sky_sun[0], s.sky_sun[1], s.sky_sun[2], s.sky_horizon);
    // the noises' offset: the march's origin plus the drift modulo the noises' common period, in double before it narrows
    const double ox = cx + (drift != nullptr ? drift[0] : s.drift[0]), oz = cz + (drift != nullptr ? drift[1] : s.drift[1]);
    const auto modulo = [](double v, double period) { const double m = std::fmod(v, period); return static_cast<float>(m < 0 ? m + period : m); };
    set4(p.cloud, s.coverage, s.density, modulo(ox, kNoisePeriod), modulo(oz, kNoisePeriod));
    set4(p.slab, s.shell[0], s.shell[1] - s.shell[0], static_cast<float>(s.seed), kCloudMarchFar);
    if (s.cloud_reference) set4(p.march, 4096.0f, kFineStepScale * 0.25f, kFineStepMin * 0.25f, kCoarseSteps);
    else set4(p.march, static_cast<float>(s.cloud_steps), kFineStepScale, kFineStepMin, kCoarseSteps);
    set4(p.map, static_cast<float>(s.map_corner[0] - ox), static_cast<float>(s.map_corner[1] - oz), static_cast<float>(1.0 / (WeatherMap::kTexel * WeatherMap::kSize)), 1.0f / CloudNoise::kTile);
    if (s.cloud_reference) {
        const float growth = std::pow(kLightGrowth, 0.25f);
        set4(p.light, kLightFirst * (growth - 1.0f) / (kLightGrowth - 1.0f), growth, kLightLong, kLightLongLength);
        set4(p.light_march, kLightSteps * 4.0f, kLightShapeSteps * 4.0f, kLightCone, light_turn);
    } else {
        set4(p.light, kLightFirst, kLightGrowth, kLightLong, kLightLongLength);
        set4(p.light_march, kLightSteps, kLightShapeSteps, kLightCone, light_turn);
    }
    set4(p.sun_top, s.sun_top[0], s.sun_top[1], s.sun_top[2], 0);
    for (std::size_t k = 0; k < kCloudTypes; ++k) {
        set4(p.type_column[k], s.types[k].base, s.types[k].thin, s.types[k].thick, s.types[k].anvil);
        set4(p.type_profile[k], s.types[k].ramp, s.types[k].taper, 0, 0);
    }
    if (!s.cloud_field) for (std::size_t k = 0; k < 8; ++k) p.quantile[k] = cpu_noise_->quantiles[k];
    // the detail's first octave fades out between 1.25 of its texels and 2.5 per two pixels, its second at 0.4 of that, which shimmered in motion;
    // the near span marches while the camera is within its reach of the shell
    const float detail_fade = cloud_detail_fade(tan_y, v.height, span);
    set4(p.detail, 1.0f / CloudNoise::kDetailTile, s.cloud_detail ? 1.0f : 0.0f, detail_fade, 2.0f * detail_fade);
    const bool near_pass = !s.cloud_field && s.cloud_near && !s.cloud_reference && cam.position.y > s.shell[0] - kNearSplit && cam.position.y < s.shell[1] + kNearSplit;
    // the two finest lobes turn the detail's tiles, which then do not repeat with the offset's period
    double once[2] = {std::floor(ox / kNoisePeriod) * kNoisePeriod / static_cast<double>(CloudNoise::kDetailTile), std::floor(oz / kNoisePeriod) * kNoisePeriod / static_cast<double>(CloudNoise::kDetailTile)}, twice[2];
    turn_detail(once);
    std::copy_n(once, 2, twice);
    turn_detail(twice);
    set4(p.turned, tile_part(once[0]), tile_part(once[1]), tile_part(twice[0]), tile_part(twice[1]));
    set4(p.nearby, near_pass ? kNearSplit : 0.0f, kNearFoldStart, kNearFoldEnd, kNearFade);
    set4(p.erosion, kDetailCurl, s.sunlight, kNearStepMin, fibre_mean_);
    set4(p.layers, kAltoBase, kAltoTop, s.alto_steps > 0 ? s.alto_cover : 0.0f, s.cirrus_steps > 0 ? s.cirrus_cover : 0.0f);
    set4(p.layer_march, static_cast<float>(s.alto_steps), static_cast<float>(s.cirrus_steps), s.far_deck ? 1.0f : 0.0f, kCirrusBase);
    set4(p.origin, static_cast<float>(cx), 0, static_cast<float>(cz), 0);
    // the cirrus fibres' frame: along the wind stretched by their length, its offset in that frame modulo the fibres' tile
    const double wx = static_cast<double>(s.drift_dir[0]), wz = static_cast<double>(s.drift_dir[1]);
    set4(p.cirrus, s.drift_dir[0], s.drift_dir[1], modulo((ox * wx + oz * wz) / kCirrusFibreLength + s.cirrus_offset[0], kCirrusFibrePeriod), modulo(-ox * wz + oz * wx + s.cirrus_offset[1], kCirrusFibrePeriod));
    set4(p.air, s.air[0], s.air[1], s.air[2], s.air[3]);
    set4(p.air_heights, s.air_heights[0], s.air_heights[1], static_cast<float>(s.cloud_debug), static_cast<float>(s.cloud_shading));
    set4(p.wind, s.skew[0], s.skew[1], s.deck[0], 1);
    set4(p.zones, static_cast<float>(s.zone_count), s.zone_fog_base, s.map_type, s.deck[1]);
    set4(p.fog_layer, s.fog_layer[0], s.fog_layer[1], s.cloud_light, s.cloud_fade);
    for (std::uint32_t i = 0; i < s.zone_count; ++i) { p.zone[i] = s.zone_records[i]; p.zone[i].centre[1] += v.scene_y; }
    s.land_block(cx + s.flat_origin[0], cz + s.flat_origin[1], p.land);
    set4(p.shells, s.shells[0], s.shells[1], s.shells[2], s.shells[3]);
    set4(p.open, s.deck[0], s.deck[1], s.uneven ? 1.0f : 0.0f, s.layered() ? 1.0f : 0.0f);
    set4(p.wind_second, s.second_wind[0], s.second_wind[1], s.second_wind[2], 0);
    for (std::size_t k = 0; k < kCloudTypes; ++k) set4(p.second_column[k], s.second_types[k].base, s.second_types[k].thin, s.second_types[k].thick, s.second_types[k].anvil);
    const rn::RainShowers::Rows rain = s.showers.rows(cx + s.flat_origin[0], 0, cz + s.flat_origin[1]);
    std::copy_n(rain.place, 4, p.rain[0]); std::copy_n(rain.fall, 4, p.rain[1]); std::copy_n(rain.fold, 4, p.rain[2]);
    p.rain[1][3] = s.veil_rain();
    set4(p.rain[3], s.rain_even, rain.bounds[1], rain.bounds[2], s.rain_between);
    if (s.cloud_field) {
        // fsMarchField's own terms: the drift as it is, the slab of the weather, its top's offset downwind
        set4(p.cloud, s.coverage, s.density, static_cast<float>(s.drift[0]), static_cast<float>(s.drift[1]));
        set4(p.slab, s.altitude, s.thickness, static_cast<float>(s.seed), kCloudMarchFar);
        set4(p.wind, s.skew[0] * s.thickness, s.skew[1] * s.thickness, 0, 1);
    }
}

CloudFeature::MarchInputs CloudFeature::march_inputs(rn::Renderer& r) const {
    r::Device& dev = r.device();
    const Shared& s = *shared_;
    const auto table = [&](std::uint64_t id) {
        const std::uint32_t index = r.texture_index(id);
        return index != 0 ? dev.bindless_alias(index, r::kBindlessGlobalWindow) : 0u;
    };
    MarchInputs in;
    in.push.sampler = r.sampler_index(false, false);
    in.push.sky_view = table(s.sky_view);
    in.push.sky_sampler = r.sampler_index(true, false);
    if (s.cloud_field) {
        if (dev.capabilities().binding == r::BindingModel::TextureSlots && in.push.sky_view != 0) in.slot_reads.push_back(r.texture_handle(s.sky_view));
        return in;
    }
    in.push.weather_map = table(s.cloud_map);
    in.push.ground = table(s.cloud_ground);
    in.push.wrap_sampler = r.sampler_index(true, true);
    if (s.layer) { in.push.relief = table(s.cloud_relief); return in; }  // its shadow map reads no more; a texture slots device draws none
    in.push.noise = dev.bindless_index(noise_);
    in.push.detail = dev.bindless_index(detail_);
    in.push.mean = table(s.cloud_mean);
    in.push.cells = dev.bindless_index(cells_);
    in.push.places = table(s.cloud_places);
    // a texture slots device binds only declared global textures: the tables and the noises live outside the graph
    if (dev.capabilities().binding == r::BindingModel::TextureSlots) {
        in.named = {in.push.weather_map != 0 ? r.texture_handle(s.cloud_map) : r::TextureHandle{}, in.push.mean != 0 ? r.texture_handle(s.cloud_mean) : r::TextureHandle{}, cells_, noise_, detail_,
                    in.push.places != 0 ? r.texture_handle(s.cloud_places) : cells_, in.push.ground != 0 ? r.texture_handle(s.cloud_ground) : cells_};
        in.slot_reads.assign(in.named.begin(), in.named.end());
        if (in.push.sky_view != 0) in.slot_reads.push_back(r.texture_handle(s.sky_view));
        std::erase_if(in.slot_reads, [](r::TextureHandle h) { return !h.valid(); });
    }
    return in;
}

// the map named for the camera block, after the frame camera planned the rows it draws this frame, so the frame reads what it draws
void CloudFeature::show_shadow(rn::Renderer& r) {
    Shared& s = *shared_;
    s.shadow_read = false;
    s.shadow_share = 1;
    if (shadow_rows_ != 0) shadow_whole_ = false;  // planned in a frame that never drew them
    shadow_rows_ = 0;
    if (!(s.volumetric || s.layer) || s.shadow_size == 0) return;
    if (r.advances_history() && (s.layer ? layer_ready(r) : ready(r) && noise_ready(r.device()))) plan_shadow(r);
    if ((!shadow_whole_ && shadow_rows_ == 0) || s.shadow_undim <= 0.0f) return;
    const schema::Vec3& ro = r.render_origin();
    rn::Renderer::CloudShadow c;
    c.texture = shadow_;
    if (shadow_layer_) {
        set4(c.map, static_cast<float>(shadow_centre_[0] - s.drift[0] - static_cast<double>(ro.x)), static_cast<float>(shadow_centre_[1] - s.drift[1] - static_cast<double>(ro.z)), kShadowNear, shadow_warp());
        set4(c.sun, s.sun_direction[0], s.sun_direction[1], s.sun_direction[2], s.shadow_undim);
        set4(c.shell, s.altitude, s.altitude + 1.0f, 1, 0);
    } else {
        set4(c.map, static_cast<float>(shadow_centre_[0] - static_cast<double>(ro.x)), static_cast<float>(shadow_centre_[1] - static_cast<double>(ro.z)), kShadowNear, shadow_warp());
        set4(c.sun, shadow_sun_[0], shadow_sun_[1], shadow_sun_[2], s.shadow_undim);
        // with a depth that knows its heights the middle of the second layer, whose depth lies beside it
        set4(c.shell, s.shell[0], s.shell[1], s.cloud_fade, !shadow_layered_ ? 0.0f : s.second ? 0.5f * (s.shells[2] + s.shells[3]) : 1.0f);
    }
    if (shadow_fade_ < 1.0) {
        c.last = shadow_last_;
        c.last_centre[0] = static_cast<float>(shadow_last_centre_[0] - s.drift[0] - static_cast<double>(ro.x));
        c.last_centre[1] = static_cast<float>(shadow_last_centre_[1] - s.drift[1] - static_cast<double>(ro.z));
        c.share = s.shadow_share = static_cast<float>(shadow_fade_);
    }
    c.lights = s.shadow_lights;
    r.set_cloud_shadow(c);
    s.shadow_read = s.shadow_lights;
}

r::TextureHandle CloudFeature::shadow_target(r::Device& dev, const char* name) const { return cloud_target(dev, shadow_size_, shadow_size_, shadow_layered_ ? r::Format::RGBA16Float : r::Format::R16Float, name); }

// the map on the screen becomes the last one and the next is drawn into the other texture; false without a second texture
bool CloudFeature::keep_last_shadow(r::Device& dev) {
    if (!shadow_last_.valid()) {
        shadow_last_ = shadow_target(dev, "weather-clouds-shadow-last");
        shadow_last_state_ = r::ResourceState::Common;
        if (!shadow_last_.valid()) return false;
        count_shadow_bytes();
    }
    std::swap(shadow_, shadow_last_);
    std::swap(shadow_state_, shadow_last_state_);
    for (int k = 0; k < 2; ++k) shadow_last_centre_[k] = shadow_centre_[k] + (shadow_layer_ ? 0.0 : shared_->drift[k]);
    return true;
}

// a quarter of the map's rows, or the whole of it where its spot, its light or its clouds jumped; a map whose middle moved fades in over the
// one before it, but a still, a teleport, another world, a step back in time and a light that jumped take the new one at once
void CloudFeature::plan_shadow(rn::Renderer& r) {
    const Shared& s = *shared_;
    device_ = &r.device();
    if (shadow_ran_ && !shadow_ran_->load(std::memory_order_acquire)) {
        shadow_whole_ = false;
        shadow_state_ = shadow_before_;
    }
    const bool layered = !s.layer && s.layered();
    if (shadow_size_ != s.shadow_size || shadow_layer_ != s.layer || shadow_layered_ != layered) drop_shadow();
    shadow_layer_ = s.layer;
    shadow_layered_ = layered;
    if (!shadow_.valid()) {
        shadow_size_ = s.shadow_size;
        shadow_ = shadow_target(r.device(), "weather-clouds-shadow-map");
        shadow_state_ = r::ResourceState::Common;
        if (!shadow_.valid()) return;
        count_shadow_bytes();
    }
    const schema::Vec3& ro = r.render_origin();
    const rn::Mat4& eye = r.camera().world;
    const double at[2] = {static_cast<double>(ro.x) + static_cast<double>(eye.m[12]), static_cast<double>(ro.z) + static_cast<double>(eye.m[14])};
    // a Flat world's origin that moved takes the map's middle along, and the drift it was drawn at
    for (int k = 0; k < 2; ++k) {
        const double by = s.flat_origin[k] - shadow_flat_[k];
        if (!shadow_layer_) shadow_centre_[k] -= by;
        shadow_drift_[k] += by;
        shadow_flat_[k] = s.flat_origin[k];
    }
    const float turn = s.sun_direction[0] * shadow_sun_[0] + s.sun_direction[1] * shadow_sun_[1] + s.sun_direction[2] * shadow_sun_[2];
    double jump = std::max(std::abs(s.drift[0] - shadow_drift_[0]), std::abs(s.drift[1] - shadow_drift_[1]));
    if (layered) jump = std::max(jump, static_cast<double>(std::abs(s.shell[0] - shadow_base_)));
    shadow_base_ = s.shell[0];
    const double passed = s.seconds - shadow_seconds_;
    shadow_stood_ = passed > 0.0 ? 0u : shadow_stood_ + 1;
    // where time stands still it fades by frames, but not between two steps of a simulation
    const double fades = (passed > 0.0 ? passed : shadow_stood_ > kShadowStands ? 1.0 / 60.0 : 0.0) / kShadowFade;
    bool cut = !shadow_whole_ || shadow_resets_ != s.cloud_resets || shadow_world_ != s.world || passed < 0.0 || turn < kShadowJump, off = false;
    double away = 0, centre[2];
    for (int k = 0; k < 2; ++k) {
        const double on_clouds = at[k] + s.drift[k];
        cut = cut || std::abs(on_clouds - shadow_spot_[k]) > kShadowSnap;
        shadow_spot_[k] = on_clouds;
        centre[k] = shadow_layer_ ? on_clouds : std::round((at[k] + s.flat_origin[k]) / kShadowSnap) * kShadowSnap - s.flat_origin[k];  // the lattice is the world's
        away = std::max(away, std::abs(shadow_centre_[k] - (shadow_layer_ ? on_clouds : at[k])));
        off = off || (!shadow_layer_ && std::abs(centre[k] - shadow_centre_[k]) > 1e-3);
    }
    shadow_seconds_ = s.seconds;
    shadow_resets_ = s.cloud_resets;
    shadow_world_ = s.world;
    shadow_fade_ = cut ? 1.0 : std::min(1.0, shadow_fade_ + fades);
    // a step that falls due while a fade runs waits for its end
    const bool moves = cut || ((off || away > kShadowSnap) && (shadow_fade_ >= 1.0 || away > kShadowWait));
    if (moves && !cut) shadow_fade_ = keep_last_shadow(r.device()) ? std::min(1.0, fades) : 1.0;
    if (moves) std::copy(std::begin(centre), std::end(centre), shadow_centre_);
    if (shadow_layer_) { plan_layer_shadow(moves, static_cast<float>(r.world_origin_double().y + static_cast<double>(eye.m[13]))); return; }
    // Both the depth along the ray and its projection onto the cloud base depend on this direction.
    const bool turned = !std::equal(std::begin(s.sun_direction), std::end(s.sun_direction), shadow_sun_);
    const bool whole = moves || turned || jump > kShadowDrift;
    shadow_drift_[0] = s.drift[0];
    shadow_drift_[1] = s.drift[1];
    if (whole) {
        std::copy(std::begin(s.sun_direction), std::end(s.sun_direction), shadow_sun_);
        shadow_band_ = 0;
        shadow_first_ = 0;
        shadow_rows_ = shadow_size_;
        return;
    }
    shadow_rows_ = shadow_size_ / kShadowBands;
    shadow_first_ = shadow_band_ * shadow_rows_;
    shadow_band_ = (shadow_band_ + 1) % kShadowBands;
}

// the layer's map, drawn whole where its middle moved, the light turned or the weather changed; between that the wind only moves it, but over
// zones, whose cover stands still, no further than kLayerSlide. Around the same middle its texels stay on the clouds, so no edge jumps
void CloudFeature::plan_layer_shadow(bool moves, float height) {
    const Shared& s = *shared_;
    const float under = std::max(s.altitude - height, 0.5f * s.altitude);  // from a camera high up the ground is still far below the layer
    const float weather[] = {s.coverage, s.density, s.shadow_deck, static_cast<float>(s.zone_count), s.on_land ? s.clouds.cloud_terrain : 0.0f, s.on_land ? s.clouds.cloud_peaks : 0.0f,
                             s.second ? s.clouds.second_coverage : 0.0f, s.second ? s.clouds.second_density : 0.0f, s.second ? s.second_plane : 0.0f};
    std::uint64_t key = core::xxh64(weather, sizeof weather, s.seed ^ s.cloud_map_key);
    if (s.zone_count > 0) key = core::xxh64(s.zone_records.data(), s.zone_count * sizeof s.zone_records[0], key);
    const float turn = s.sun_direction[0] * shadow_sun_[0] + s.sun_direction[1] * shadow_sun_[1] + s.sun_direction[2] * shadow_sun_[2];
    // sky_clouds.slang's layer_ray: the light meets the layer nearer than its straight way does, the more so the lower it stands
    const float down = std::max(s.sun_direction[1], 0.05f), level = std::max(std::hypot(s.sun_direction[0], s.sun_direction[2]), 1e-4f), up = std::min(down / level, 50.0f);
    const float bend = under * (1.0f / down - 1.0f / (level * std::sqrt(up * up + kLayerBend * kLayerBend))), lean[2] = {s.sun_direction[0] * bend, s.sun_direction[2] * bend};
    const float leant = std::max(std::abs(lean[0] - layer_lean_[0]), std::abs(lean[1] - layer_lean_[1]));
    if (s.on_land && s.ground != nullptr) key = core::xxh64(&s.ground->hash, sizeof s.ground->hash, key);
    const double slid = std::max(std::abs(s.drift[0] - shadow_drift_[0]), std::abs(s.drift[1] - shadow_drift_[1]));
    if (!moves && key == layer_key_ && turn >= kShadowTurn && std::abs(under - layer_under_) <= kLayerUnder && leant <= kLayerLean && ((s.zone_count == 0 && !s.on_land) || slid <= kLayerSlide)) return;
    layer_key_ = key;
    layer_under_ = under;
    std::copy(std::begin(s.sun_direction), std::end(s.sun_direction), shadow_sun_);
    for (int k = 0; k < 2; ++k) {
        layer_lean_[k] = lean[k];
        shadow_drift_[k] = s.drift[k];
    }
    shadow_first_ = 0;
    shadow_rows_ = shadow_size_;
    ++shared_->layer_shadow_draws;
}

// the planned rows before the scene's passes; every camera's passes read the map in their own graph
void CloudFeature::record_shadow(rn::FeatureFrame& f) {
    const Shared& s = *shared_;
    if (!shadow_.valid() || (shadow_rows_ == 0 && f.renderer.cloud_shadow() == nullptr)) return;
    const rg::TextureId map = f.graph.import_texture(shadow_, shadow_state_, "weather-clouds-shadow-map");
    if (shadow_rows_ != 0) {
        JAGE_PROFILE_ZONE("weather.render.cloud_shadow", "weather");
        if (!shadow_layer_) draw_land(f.renderer, f.graph, march_view(f));
        const float size = static_cast<float>(shadow_size_);
        CloudParams p{};
        if (shadow_layer_) {
            // the layer's own terms, absolute as sky.slang's: its drift, its map's corner, the light, the zones
            set4(p.cloud, s.coverage, s.density, static_cast<float>(shadow_drift_[0]), static_cast<float>(shadow_drift_[1]));
            set4(p.slab, s.altitude, 1, static_cast<float>(s.seed), layer_under_);
            set4(p.sun_dir, shadow_sun_[0], shadow_sun_[1], shadow_sun_[2], 1);
            set4(p.map, static_cast<float>(s.map_corner[0]), static_cast<float>(s.map_corner[1]), 0, 0);
            set4(p.light, s.shadow_deck, 0, 0, 0);
            set4(p.zones, static_cast<float>(s.zone_count), 0, 0, 0);
            for (std::uint32_t i = 0; i < s.zone_count; ++i) p.zone[i] = s.zone_records[i];
            s.land_block(s.flat_origin[0], s.flat_origin[1], p.land);
            set4(p.shadow_map, static_cast<float>(shadow_centre_[0] - shadow_drift_[0]), static_cast<float>(shadow_centre_[1] - shadow_drift_[1]), kShadowNear, shadow_warp());
        } else {
            base_params(march_view(f), std::max(1u, s.cloud_span), 0.0f, p);
            set4(p.sun_dir, shadow_sun_[0], shadow_sun_[1], shadow_sun_[2], 1);
            set4(p.shadow_map, static_cast<float>(shadow_centre_[0] - static_cast<double>(p.origin[0])), static_cast<float>(shadow_centre_[1] - static_cast<double>(p.origin[2])), kShadowNear, shadow_warp());
        }
        set4(p.target, size, size, 1.0f / size, 1.0f / size);
        const rg::BufferId params = f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-clouds-shadow-params");
        shadow_ran_ = std::make_shared<std::atomic<bool>>(false);
        shadow_before_ = shadow_state_;
        const MarchForm* form = shadow_layer_ ? nullptr : march_form(f.renderer);
        if (form != nullptr && !form->shadow.valid()) form = nullptr;
        draw_rows(f.renderer, f.graph, RowsPass{"weather-clouds-shadow-map", map, params, shadow_layer_ ? layer_shadow_pipeline_ : form != nullptr ? form->shadow : shadow_layered_ ? shadow_layered_pipeline_ : shadow_pipeline_,
                                                shadow_layer_ ? &layer_shadow_fs_ : form != nullptr ? &form->shadow_fs : &shadow_fs_, shadow_size_, shadow_size_, shadow_first_, shadow_rows_, false, shadow_ran_});
        shadow_whole_ = true;
        shadow_rows_ = 0;
    }
    f.graph.export_resource(map, r::ResourceState::ShaderRead);
    shadow_state_ = r::ResourceState::ShaderRead;
    if (const rn::Renderer::CloudShadow* shown = f.renderer.cloud_shadow(); shown != nullptr) {
        rg::TextureId last;
        if (shown->last.valid()) {
            last = f.graph.import_texture(shadow_last_, shadow_last_state_, "weather-clouds-shadow-last");
            f.graph.export_resource(last, r::ResourceState::ShaderRead);
            shadow_last_state_ = r::ResourceState::ShaderRead;
        }
        f.renderer.set_cloud_shadow_id(map, last);
    }
    while (names_.size() > 64) names_.pop_front();
}

// the sky deck for the key the presenter names, ahead of the frame's bake: the first one whole, a later key's an eighth of its rows a frame
// beside the one the bake reads, which it replaces once whole
void CloudFeature::advance_deck(rn::Renderer& r) {
    const Shared& s = *shared_;
    const bool first = deck_key_ == 0;
    if (s.deck_key == deck_key_) { deck_next_ = 0; return; }
    const std::uint32_t back = first ? deck_front_ : deck_front_ ^ 1u;
    if (deck_next_ != 0 && deck_ev_[back] != s.table_ev100) deck_next_ = 0;  // its bands would differ in their units
    if (!ready(r) || !noise_ready(r.device())) return;
    r::Device& dev = r.device();
    r.submit_texture_uploads();  // the tables this frame made
    const MarchInputs in = march_inputs(r);
    if (in.push.weather_map == 0 || in.push.mean == 0 || in.push.sky_view == 0) return;  // drawn once a key: never before its inputs are on the device
    if (!deck_[back].valid()) {
        deck_[back] = cloud_target(dev, kDeckW, kDeckH, r::Format::RGBA16Float, "weather-clouds-sky-deck");
        deck_state_[back] = r::ResourceState::Common;
        if (!deck_[back].valid()) return;
        count_shadow_bytes();
    }
    if (deck_next_ == 0) {
        deck_next_ = s.deck_key;  // a deck in flight is finished before the newest key starts
        deck_band_ = 0;
        deck_ev_[back] = s.table_ev100;
        std::copy(std::begin(s.sun_direction), std::end(s.sun_direction), deck_sun_[back]);
        std::copy(std::begin(s.deck_spot), std::end(s.deck_spot), deck_from_);
    }
    JAGE_PROFILE_ZONE("weather.render.sky_deck", "weather");
    MarchView v;
    v.axes.right = {1, 0, 0};
    v.axes.up = {0, 1, 0};
    v.axes.forward = {0, 0, -1};
    v.x = deck_from_[0] - s.flat_origin[0];
    v.z = deck_from_[2] - s.flat_origin[1];
    v.scene_y = static_cast<float>(r.scene_origin_flat().y);
    v.axes.position = {static_cast<float>(v.x), static_cast<float>(std::max(deck_from_[1], 0.0)), static_cast<float>(v.z)};
    v.height = kDeckH;
    CloudParams p{};
    base_params(v, std::max(1u, s.cloud_span), 0.0f, p);
    set4(p.target, static_cast<float>(kDeckW), static_cast<float>(kDeckH), 1.0f / static_cast<float>(kDeckW), 1.0f / static_cast<float>(kDeckH));
    p.air_heights[2] = 0.0f;  // never a debug view: the bake keeps the deck past it
    // the detail fades by the deck's own texels, not a camera's pixels
    const float fade = 0.5f * CloudNoise::kDetailTile / static_cast<float>(CloudNoise::kDetailSize) * static_cast<float>(kDeckW) / 6.2831853f;
    p.detail[2] = fade;
    p.detail[3] = 2.0f * fade;
    if (!deck_graph_) deck_graph_ = std::make_unique<rg::Graph>(dev);
    rg::Graph& graph = *deck_graph_;
    r.begin_ahead(graph);
    draw_land(r, graph, v);
    const rg::BufferId params = r.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-clouds-sky-deck-params");
    const rg::TextureId deck = graph.import_texture(deck_[back], deck_state_[back], "weather-clouds-sky-deck");
    const std::uint32_t rows = first ? kDeckH : kDeckRows;
    draw_rows(r, graph, RowsPass{"weather-clouds-sky-deck", deck, params, deck_pipeline_, &deck_fs_, kDeckW, kDeckH, deck_band_ * kDeckRows, rows, deck_band_ == 0});
    if (!r.submit_ahead(graph)) { deck_next_ = 0; return; }
    deck_state_[back] = r::ResourceState::ShaderRead;
    deck_band_ += rows / kDeckRows;
    if (deck_band_ < kDeckBands) return;
    // Compare the first bands too: the sun can stop before the last band arrives.
    deck_turn_ = !first && (!std::equal(std::begin(deck_sun_[back]), std::end(deck_sun_[back]), deck_sun_[deck_front_]) ||
                            !std::equal(std::begin(s.sun_direction), std::end(s.sun_direction), deck_sun_[back]));
    deck_front_ = back;
    deck_key_ = deck_next_;
    deck_next_ = 0;
    ++shared_->decks;
}

void CloudFeature::read_land(const rg::Graph& graph, rg::PassDesc& pass, MarchInputs& in) const {
    if (!land_in(graph)) return;
    pass.reads.push_back(rg::ResourceUse{land_id_, rg::Access::ShaderRead});
    in.push.land = device_->bindless_index(land_);
    if (in.named[6].valid()) in.named[6] = land_;
}

void CloudFeature::draw_land(rn::Renderer& r, rg::Graph& graph, const MarchView& v) {
    const Shared& s = *shared_;
    const CloudGroundMap* const g = s.ground.get();
    if (land_in(graph) || !s.on_land || s.layer || s.cloud_field || g == nullptr || r.texture_index(s.cloud_ground) == 0) return;
    const std::uint32_t w = g->width * 4, h = g->depth;
    if (land_w_ != w || land_h_ != h) drop_land();
    if (!land_.valid()) {
        land_ = cloud_target(r.device(), w, h, r::Format::RGBA16Float, "weather-clouds-land");
        if (!land_.valid()) return;
        land_w_ = w;
        land_h_ = h;
    }
    if (land_ran_ && !land_ran_->load(std::memory_order_acquire)) {
        land_key_ = 0;
        land_state_ = land_before_;
    }
    CloudParams p{};
    base_params(v, std::max(1u, s.cloud_span), 0.0f, p);
    set4(p.target, static_cast<float>(w), static_cast<float>(h), 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h));
    // the moisture moves on in steps, so a sky at rest draws nothing and the same moment draws the same map
    for (int k = 0; k < 2; ++k) p.land[4][k] = std::floor(p.land[4][k] * kLandAirSteps) / kLandAirSteps;
    const float* const at[] = {p.land[2], p.land[3], p.land[4], p.land[5], p.land[6], p.zones};
    std::uint64_t key = core::xxh64(&g->hash, sizeof g->hash, 1);
    for (const float* row : at) key = core::xxh64(row, 4 * sizeof(float), key);
    key = core::xxh64(p.cloud, 2 * sizeof(float), key);
    key = core::xxh64(p.type_column, sizeof p.type_column, key);
    key = core::xxh64(p.second_column, sizeof p.second_column, key);
    if (s.zone_count > 0) key = core::xxh64(p.zone, s.zone_count * sizeof p.zone[0], key);
    key = std::max<std::uint64_t>(key, 1);
    land_id_ = graph.import_texture(land_, land_state_, "weather-clouds-land");
    if (key != land_key_) {
        const rg::BufferId params = r.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-clouds-land-params");
        land_ran_ = std::make_shared<std::atomic<bool>>(false);
        land_before_ = land_state_;
        draw_rows(r, graph, RowsPass{"weather-clouds-land", land_id_, params, land_pipeline_, &land_fs_, w, h, 0, h, false, land_ran_});
        land_key_ = key;
        ++shared_->land_draws;
    } else {
        graph.export_resource(land_id_, r::ResourceState::ShaderRead);
    }
    land_state_ = r::ResourceState::ShaderRead;
    land_graph_ = &graph;
    land_declaration_ = graph.declaration();
}

void CloudFeature::draw_tiles(rn::Renderer& r, rg::Graph& graph, const MarchView& v, CloudParams& p) {
    const Shared& s = *shared_;
    set4(p.tiles, 0, 0, 0, 0);
    // over level country without a spread the plain form of the march has little empty air to leave out, and reads no spans
    if (!s.on_land || s.cloud_whole_rays || s.cloud_reference || s.layer || s.cloud_field || !tile_parts_pipeline_.valid() || !tiles_pipeline_.valid() || !spans_pipeline_.valid() || r.texture_index(s.cloud_map) == 0) return;
    for (TileTable& t : tiles_.table) if (!t.texture.valid()) t.texture = cloud_target(r.device(), kCloudTiles, kCloudTiles, r::Format::RGBA16Float, "weather-clouds-tiles");
    if (!tiles_.parts.texture.valid()) tiles_.parts.texture = cloud_target(r.device(), kTileParts, kTileParts, r::Format::RGBA16Float, "weather-clouds-tile-parts");
    if (!tiles_.table[0].texture.valid() || !tiles_.table[1].texture.valid() || !tiles_.parts.texture.valid()) return;
    // a second view of the same graph takes the table the first one brought in
    const bool here = tiles_graph_ == &graph && tiles_declaration_ == graph.declaration();
    if (!here && tiles_ran_ && !tiles_ran_->load(std::memory_order_acquire)) tiles_ = tiles_before_;
    const double drift[2] = {s.drift[0] - s.flat_origin[0], s.drift[1] - s.flat_origin[1]};
    // the moisture's turns are left out: they go with the drift, which the tiles' spare height takes in
    const float* const rows[] = {p.land[2], p.land[3], p.land[5], p.land[6], p.shells, p.slab, p.zones, p.wind_second};
    std::uint64_t sky = s.ground != nullptr ? s.ground->hash : 0u;
    for (const float* const row : rows) sky = core::xxh64(row, 4 * sizeof(float), sky);
    // a new seed or type is in the rows before its map is there
    sky = core::xxh64(&s.cloud_map_key, sizeof s.cloud_map_key, sky);
    sky = core::xxh64(p.land[4] + 2, 2 * sizeof(float), sky);
    sky = core::xxh64(p.cloud, 2 * sizeof(float), sky);
    sky = core::xxh64(p.wind, 3 * sizeof(float), sky);
    sky = core::xxh64(p.type_column, sizeof p.type_column, sky);
    sky = core::xxh64(p.second_column, sizeof p.second_column, sky);
    sky = core::xxh64(s.cloud_empty_at, sizeof s.cloud_empty_at, sky);
    if (s.zone_count > 0) sky = core::xxh64(p.zone, s.zone_count * sizeof p.zone[0], sky);
    sky = std::max<std::uint64_t>(sky, 1);
    if (!here) {
        // on a lattice of drifts, so a moment has one table however it was come to
        const double at[2] = {std::floor(drift[0] / kTileStep + 0.5) * kTileStep, std::floor(drift[1] / kTileStep + 0.5) * kTileStep};
        const TileTable& stands = tiles_.table[tiles_.shown];
        const bool whole = !r.awaiting_assets() || r.whole_frames(), wanted = stands.sky != sky || !std::equal(at, at + 2, stands.drift) || !std::equal(s.map_corner, s.map_corner + 2, stands.map);
        tiles_before_ = tiles_;
        // a table under way is finished before the newest sky's begins, so changes shorter than one never starve it
        if (wanted && (whole || tiles_.next >= kTileParts)) {
            TileTable& t = tiles_.table[tiles_.shown ^ 1u];
            t.sky = sky;
            for (int k = 0; k < 2; ++k) { t.map[k] = s.map_corner[k]; t.drift[k] = at[k]; }
            const double from[2] = {at[0] + s.flat_origin[0], at[1] + s.flat_origin[1]};
            tiles_params_ = {};
            base_params(v, std::max(1u, s.cloud_span), 0.0f, tiles_params_, from);
            const double tile = WeatherMap::kTexel * WeatherMap::kSize / kCloudTiles;
            set4(tiles_params_.spans, static_cast<float>((s.cloud_empty_at[0] + at[0] - s.map_corner[0]) / tile), static_cast<float>((s.cloud_empty_at[1] + at[1] - s.map_corner[1]) / tile), 0, static_cast<float>(s.cloud_empty_at[2] / tile));
            tiles_.next = 0;
        }
        const std::uint32_t shown = tiles_.shown;
        rg::TextureId ids[2];
        if (tiles_.next < kTileParts) {
            const std::uint32_t back = shown ^ 1u, first = tiles_.next, count = whole ? kTileParts - first : kPartRows;
            TileTable& t = tiles_.table[back];
            // strips from two maps or two skies make no table
            if (t.sky != sky || !std::equal(t.map, t.map + 2, s.map_corner)) t.sky = 0;
            const rg::BufferId params = r.frame_constants(graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&tiles_params_), sizeof tiles_params_), "weather-clouds-tiles-params");
            tiles_ran_ = std::make_shared<std::atomic<bool>>(false);
            const rg::TextureId parts = graph.import_texture(tiles_.parts.texture, tiles_.parts.state, "weather-clouds-tile-parts");
            draw_rows(r, graph, RowsPass{"weather-clouds-tile-parts", parts, params, tile_parts_pipeline_, &tile_parts_fs_, kTileParts, kTileParts, first, count, first == 0, tiles_ran_});
            tiles_.parts.state = r::ResourceState::ShaderRead;
            tiles_.next += count;
            shared_->tile_rows += count;
            if (tiles_.next >= kTileParts) {
                ids[back] = graph.import_texture(t.texture, t.state, "weather-clouds-tiles");
                draw_rows(r, graph, RowsPass{"weather-clouds-tiles", ids[back], params, tiles_pipeline_, &tiles_fs_, kCloudTiles, kCloudTiles, 0, kCloudTiles, true, {}, parts, r.device().bindless_index(tiles_.parts.texture)});
                t.state = r::ResourceState::ShaderRead;
                tiles_.shown = back;
                ++shared_->tile_draws;
            }
        }
        TileTable& reads = tiles_.table[tiles_.shown];
        if (!ids[tiles_.shown].valid() && reads.sky != 0) {
            ids[tiles_.shown] = graph.import_texture(reads.texture, reads.state, "weather-clouds-tiles");
            graph.export_resource(ids[tiles_.shown], r::ResourceState::ShaderRead);
            reads.state = r::ResourceState::ShaderRead;
        }
        tiles_id_ = ids[tiles_.shown];
        tiles_graph_ = &graph;
        tiles_declaration_ = graph.declaration();
    }
    // the whole ray is marched until a table of this sky stands
    const TileTable& t = tiles_.table[tiles_.shown];
    if (t.sky != sky || std::hypot(drift[0] - t.drift[0], drift[1] - t.drift[1]) > kTileDrift) return;
    set4(p.tiles, static_cast<float>(t.map[0] - t.drift[0] - s.flat_origin[0] - static_cast<double>(p.origin[0])), static_cast<float>(t.map[1] - t.drift[1] - s.flat_origin[1] - static_cast<double>(p.origin[2])),
         static_cast<float>(kCloudTiles / (WeatherMap::kTexel * WeatherMap::kSize)), 1);
}

rg::TextureId CloudFeature::draw_spans(rn::Renderer& r, rg::Graph& graph, const CloudParams& p, rg::BufferId params) {
    if (p.tiles[3] <= 0.0f) return {};
    r::TextureDesc td;
    td.width = static_cast<std::uint32_t>(p.spans[0]);
    td.height = static_cast<std::uint32_t>(p.spans[1]);
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "weather-clouds-spans";
    const rg::TextureId spans = graph.create_texture(td);
    rg::PassDesc pass;
    pass.name = "weather-clouds-spans";
    rg::PassAttachment a;
    a.texture = spans;
    a.load = r::LoadOp::DontCare;
    a.store = r::StoreOp::Store;
    pass.colors = {a};
    pass.reads = {rg::ResourceUse{params, rg::Access::ShaderRead}, rg::ResourceUse{tiles_id_, rg::Access::ShaderRead}};
    pass.execute = [pipe = spans_pipeline_, slot = spans_fs_.slot("gCloud"), params, tiles = r.device().bindless_index(tiles_.table[tiles_.shown].texture), w = td.width, h = td.height](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipe);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, ctx.buffer(params), 0);
        CloudPush push;
        push.tiles = tiles;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(pass));
    return spans;
}

// rows of a kept target from the clouds' inputs, left for the shaders
void CloudFeature::draw_rows(rn::Renderer& r, rg::Graph& graph, const RowsPass& d) {
    names_.emplace_back(d.name);
    rg::PassDesc pass;
    pass.name = names_.back();
    rg::PassAttachment a;
    a.texture = d.target;
    a.load = d.rows == d.height ? r::LoadOp::DontCare : d.fresh ? r::LoadOp::Clear : r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    pass.colors = {a};
    pass.reads = {rg::ResourceUse{d.params, rg::Access::ShaderRead}};
    MarchInputs inputs = march_inputs(r);
    read_land(graph, pass, inputs);
    if (d.parts.valid()) {
        pass.reads.push_back(rg::ResourceUse{d.parts, rg::Access::ShaderRead});
        inputs.push.tiles = d.parts_index;
    }
    pass.execute = [d, slot = d.fragment->slot("gCloud"), named = named_slots(*d.fragment), inputs = std::move(inputs)](rg::PassContext& ctx) {
        if (!inputs.slot_reads.empty()) ctx.list.use_resources(inputs.slot_reads, {});
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(d.width), static_cast<float>(d.height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, static_cast<std::int32_t>(d.first), d.width, d.rows});
        ctx.list.set_pipeline(d.pipeline);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, ctx.buffer(d.params), 0);
        bind_named(ctx.list, named, inputs);
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&inputs.push), sizeof inputs.push));
        ctx.list.draw(3, 1, 0, 0);
        if (d.ran) d.ran->store(true, std::memory_order_release);
    };
    (void)graph.add_pass(std::move(pass));
    graph.export_resource(d.target, r::ResourceState::ShaderRead);
}

void CloudFeature::record(rn::FeatureFrame& f) {
    over_water_ = Composite{};
    const Shared& s = *shared_;
    const bool draws = s.volumetric && !f.camera.camera.orthographic && can_draw(f.renderer);
    // a reference-offset frame reads the history the frame it draws again read and advances none of it
    const bool reference = f.history && !f.advance_history;
    if (f.history && !reference) drew_ = draws;
    if (!draws) return;
    JAGE_PROFILE_ZONE("weather.render.clouds", "weather");
    r::Device& dev = f.renderer.device();
    end_upload(false);
    rg::TextureId motion = f.renderer.reactive_target(f);
    if (motion.valid() && !composite_pipeline(dev, 1, true).valid()) motion = {};
    const r::PipelineHandle composite = composite_pipeline(dev, f.samples, motion.valid());
    if (!composite.valid()) return;
    const schema::Vec3& ro = f.renderer.render_origin();
    const double eye_x = static_cast<double>(ro.x) + static_cast<double>(f.camera.world.m[12]), eye_z = static_cast<double>(ro.z) + static_cast<double>(f.camera.world.m[14]);
    const double cx = s.cloud_field ? 0.0 : march_origin(eye_x), cz = s.cloud_field ? 0.0 : march_origin(eye_z);
    // the clouds march in the world from the world's camera; the last frame's camera takes world points the same way
    const rn::Mat4 prev_world_vp = f.prev_view_projection * rn::Mat4::translation(static_cast<float>(cx - static_cast<double>(ro.x)), static_cast<float>(0.0 - f.renderer.world_origin_double().y), static_cast<float>(cz - static_cast<double>(ro.z)));
    const std::uint32_t span = std::max(1u, s.cloud_span);
    const std::uint32_t w2 = std::max(1u, (f.width + span - 1) / span), h2 = std::max(1u, (f.height + span - 1) / span);
    const std::uint32_t hspan = std::min(std::max(1u, s.cloud_history_span), span);
    const std::uint32_t hw = (f.width + hspan - 1) / hspan, hh = (f.height + hspan - 1) / hspan;
    // the history: the frame camera's alone; a new one on a size change or a jump (keep_history), the jitter's sequence starting with it
    const bool temporal = f.history && (!reference || (history_[0].valid() && history_w_ == hw && history_h_ == hh));
    bool keep = reference && temporal && last_keep_ && resets_seen_ == s.cloud_resets && f.frame_index == last_frame_;
    if (temporal && !reference) {
        keep = keep_history(s, w2, h2, f.frame_index, f.shaft_atlas.valid());
        if (history_w_ != hw || history_h_ != hh) {
            release_history();
            r::TextureDesc hd;
            hd.width = hw;
            hd.height = hh;
            hd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            for (int k = 0; k < 2; ++k) {
                hd.format = r::Format::RGBA16Float;
                hd.name = "weather-clouds-history";
                history_[k] = dev.create_texture(hd);
                hd.format = r::Format::RG16Float;
                hd.name = "weather-clouds-history-aux";
                aux_[k] = dev.create_texture(hd);
                history_state_[k] = aux_state_[k] = r::ResourceState::Common;
            }
            history_w_ = hw;
            history_h_ = hh;
            shared_->cloud_history_bytes = std::uint64_t{hw} * hh * 24u;
            keep = false;
        }
        if (!keep) { frames_ = 0; jitter_frame_ = 0; }
        current_ ^= 1u;
        last_keep_ = keep;
        history_ev100_[current_] = s.cloud_ev100;
        drift_then_[0] = last_drift_[0];
        drift_then_[1] = last_drift_[1];
    }
    const double* drift_before = reference ? drift_then_ : last_drift_;
    const double drift_now[2] = {s.drift[0] - s.flat_origin[0], s.drift[1] - s.flat_origin[1]};
    const std::uint32_t jitter_frame = reference && jitter_frame_ > 0 ? jitter_frame_ - 1u : jitter_frame_;

    // the light jitter moves once per own sample of a history texel: every frame at equal divisors, else every (march / history)^2
    const double light_jitter = temporal ? static_cast<double>(jitter_frame / (span * span / (hspan * hspan))) * 0.5698402909980532 : 0.0;
    const float light_turn = static_cast<float>(light_jitter - std::floor(light_jitter));
    CloudParams p{};
    base_params(march_view(f), span, light_turn, p);
    const bool near_pass = p.nearby[0] > 0;
    if (!reference) shared_->cloud_near_drew = near_pass;
    if (temporal && !reference) {
        const double px = static_cast<double>(p.camera[0]), pz = static_cast<double>(p.camera[2]), ax = static_cast<double>(p.cirrus[0]), az = static_cast<double>(p.cirrus[1]);
        shared_->cirrus_at_camera[0] = (px * ax + pz * az) / kCirrusFibreLength + static_cast<double>(p.cirrus[2]);
        shared_->cirrus_at_camera[1] = -px * az + pz * ax + static_cast<double>(p.cirrus[3]);
    }
    set4(p.target, static_cast<float>(w2), static_cast<float>(h2), 1.0f / static_cast<float>(w2), 1.0f / static_cast<float>(h2));
    p.wind[3] = static_cast<float>(hspan);
    p.sun_irradiance[3] = light_turned_ ? 1.0f : 0.0f;
    std::memcpy(p.prev_view_projection, prev_world_vp.m, sizeof p.prev_view_projection);
    std::memcpy(p.projection, f.projection.m, sizeof p.projection);
    p.shafts = f.shafts;
    set4(p.history, static_cast<float>(drift_now[0] - drift_before[0]), 0, static_cast<float>(drift_now[1] - drift_before[1]), keep ? 1.0f : 0.0f);  // an origin move is in the last view projection
    // each pixel's own samples step through the jitter's sequence: every frame at full resolution, every 4th at half, 16th at quarter, 64th at an eighth
    const std::uint32_t per_pixel = span * span, phase = temporal ? jitter_frame % per_pixel : 0u;
    int sample[2] = {0, 0};
    if (span == 2) { sample[0] = kSampleOrder[phase][0]; sample[1] = kSampleOrder[phase][1]; }
    else if (span == 4) { sample[0] = kSampleOrderQuarter[phase][0]; sample[1] = kSampleOrderQuarter[phase][1]; }
    else if (span == 8) { sample[0] = 2 * kSampleOrderQuarter[phase % 16][0] + kSampleOrder[phase / 16][0]; sample[1] = 2 * kSampleOrderQuarter[phase % 16][1] + kSampleOrder[phase / 16][1]; }
    const double jitter = static_cast<double>(jitter_frame / per_pixel) * 0.6180339887498949;
    set4(p.frame, static_cast<float>(jitter - std::floor(jitter)), 1.0f / static_cast<float>(span), static_cast<float>(std::max(kHistoryFrames / (per_pixel / (hspan * hspan)), 1u) - 1), temporal ? 1.0f : 0.0f);
    set4(p.sample, static_cast<float>(sample[0]), static_cast<float>(sample[1]), 1.0f / static_cast<float>(f.width), 1.0f / static_cast<float>(f.height));
    if (temporal && !reference) {
        last_drift_[0] = drift_now[0];
        last_drift_[1] = drift_now[1];
        ++jitter_frame_;
        frames_ = std::min(frames_ + 1, kHistoryFrames);
        shared_->cloud_history_frames = frames_;
    }
    draw_land(f.renderer, f.graph, march_view(f));
    draw_tiles(f.renderer, f.graph, march_view(f), p);
    if (p.tiles[3] > 0.0f) {
        const float across = static_cast<float>((f.width + kSpanPixels - 1) / kSpanPixels), down = static_cast<float>((f.height + kSpanPixels - 1) / kSpanPixels);
        // a texel's corner lies off its middle by this much a metre along the ray, a tenth more for the texel's own edge
        set4(p.spans, across, down, 1.1f * std::hypot(std::hypot(p.right[0], p.right[1], p.right[2]) / across, std::hypot(p.up[0], p.up[1], p.up[2]) / down), 0);
    }
    const rg::BufferId params = f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-clouds-params");
    r::TextureDesc td;
    td.width = w2;
    td.height = h2;
    td.format = r::Format::RGBA16Float;
    const bool drawn = drawn_march(dev), groups = !drawn && !s.cloud_field && march_in_groups(dev);
    const std::uint32_t across = (w2 + kMarchGroup - 1) / kMarchGroup, down = (h2 + kMarchGroup - 1) / kMarchGroup;  // the groups of the march
    shared_->march_groups = groups ? across * down : 0;
    td.usage = (groups ? r::TextureUsage::Storage : r::TextureUsage::RenderTarget) | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "weather-clouds";
    const rg::TextureId cloud = f.graph.create_texture(td);
    td.format = r::Format::RG32Float;
    td.name = "weather-clouds-depth";
    const rg::TextureId depth = f.graph.create_texture(td);
    rg::TextureId seen{};   // which groups of the march hold a cloud
    if (groups) {
        td.width = across;
        td.height = down;
        td.format = r::Format::R8Unorm;
        td.name = "weather-clouds-seen";
        seen = f.graph.create_texture(td);
    }
    // last frame's history and this frame's, read and written by the history pass; without a history the composite reads the march
    rg::TextureId then = cloud, then_aux = depth, now = cloud, now_aux = depth;
    if (temporal) {
        const std::uint32_t prev = current_ ^ 1u;
        then = f.graph.import_texture(history_[prev], history_state_[prev], "weather-clouds-history-then");
        then_aux = f.graph.import_texture(aux_[prev], aux_state_[prev], "weather-clouds-history-aux-then");
        if (reference) {
            r::TextureDesc hd;
            hd.width = hw;
            hd.height = hh;
            hd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            hd.format = r::Format::RGBA16Float;
            hd.name = "weather-clouds-reference";
            now = f.graph.create_texture(hd);
            hd.format = r::Format::RG16Float;
            hd.name = "weather-clouds-reference-aux";
            now_aux = f.graph.create_texture(hd);
        } else {
            now = f.graph.import_texture(history_[current_], history_state_[current_], "weather-clouds-history-now");
            now_aux = f.graph.import_texture(aux_[current_], aux_state_[current_], "weather-clouds-history-aux-now");
        }
    }
    const std::uint32_t point = f.renderer.sampler_index(false, false), linear = f.renderer.sampler_index(true, false);
    const rg::TextureId spans = draw_spans(f.renderer, f.graph, p, params);
    shared_->spans_read = spans.valid();
    MarchInputs inputs = march_inputs(f.renderer);
    const rg::TextureId scene_depth = f.linear_depth;
    // over the water the clouds stop at its surface and a draw in forward-transparent takes the pixels it covers (manual 38, "Clouds over the water")
    const r::PipelineHandle over = f.water_depth.valid() ? over_water_pipeline(f.renderer, f.water_targets) : r::PipelineHandle{};
    const rg::TextureId water = over.valid() ? f.water_depth : rg::TextureId{};
    const std::uint32_t side = water.valid() ? 1u : 0u;
    const MarchForm* form = march_form(f.renderer);
    const Shader& march_fs = s.cloud_field ? field_fs_ : drawn ? drawn_fs_ : form != nullptr ? form->march_fs : march_fs_;
    const std::uint32_t cb_slot = march_fs.slot("gCloud");
    r::Device* devp = &dev;
    {
        names_.emplace_back("weather-clouds-march");
        rg::PassDesc pass;
        pass.name = names_.back();
        if (groups) {
            pass.queue = r::QueueType::Graphics;
            pass.writes = {rg::ResourceUse{cloud, rg::Access::ShaderWrite}, rg::ResourceUse{depth, rg::Access::ShaderWrite}, rg::ResourceUse{seen, rg::Access::ShaderWrite}};
        } else {
            rg::PassAttachment a;
            a.texture = cloud;
            a.load = r::LoadOp::DontCare;
            a.store = r::StoreOp::Store;
            rg::PassAttachment b = a;
            b.texture = depth;
            pass.colors = {a, b};
        }
        pass.reads = {rg::ResourceUse{scene_depth, rg::Access::ShaderRead}, rg::ResourceUse{params, rg::Access::ShaderRead}};
        if (water.valid()) pass.reads.push_back(rg::ResourceUse{water, rg::Access::ShaderRead});
        if (f.shaft_atlas.valid()) pass.reads.push_back({f.shaft_atlas, rg::Access::ShaderRead});
        if (spans.valid()) pass.reads.push_back({spans, rg::Access::ShaderRead});
        read_land(f.graph, pass, inputs);
        const r::PipelineHandle pipe = s.cloud_field ? field_pipeline_ : drawn ? drawn_pipeline_ : form != nullptr ? form->march : march_pipeline_;
        const bool rescale = s.table_ev100 != s.cloud_ev100 && (s.cloud_debug == CloudDebug::Off || s.cloud_debug == CloudDebug::OwnLight);
        const float march_scale = rescale ? static_cast<float>(std::exp2(static_cast<double>(s.table_ev100) - static_cast<double>(s.cloud_ev100))) : 1.0f;
        const std::array<std::pair<rg::TextureId, std::uint32_t>, 3> outs{{{cloud, march_fs.slot("gMarchCloud")}, {depth, march_fs.slot("gMarchDepth")}, {seen, march_fs.slot("gMarchSeen")}}};
        pass.execute = [devp, pipe, params, scene_depth, water, side, spans, inputs, named = named_slots(march_fs), cb_slot, w2, h2, march_scale, groups, across, down, outs](rg::PassContext& ctx) {
            if (!inputs.slot_reads.empty()) ctx.list.use_resources(inputs.slot_reads, {});
            if (!groups) {
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w2), static_cast<float>(h2), 0, 1});
                ctx.list.set_scissor(r::Rect{0, 0, w2, h2});
            }
            ctx.list.set_pipeline(pipe);
            if (groups) for (const auto& [texture, slot] : outs) ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, slot, ctx.texture(texture), r::TextureRange{});
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, cb_slot, ctx.buffer(params), 0);
            bind_named(ctx.list, named, inputs);
            CloudPush push = inputs.push;
            push.depth = devp->bindless_index(ctx.texture(scene_depth));
            push.exposure = march_scale;
            if (spans.valid()) push.spans = devp->bindless_index(ctx.texture(spans));
            if (side != 0) { push.water = devp->bindless_index(ctx.texture(water)); push.water_side = side; }
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            if (groups) ctx.list.dispatch(across, down, 1);
            else ctx.list.draw(3, 1, 0, 0);
        };
        (void)f.graph.add_pass(std::move(pass));
    }
    if (temporal) {
        names_.emplace_back("weather-clouds-history");
        rg::PassDesc pass;
        pass.name = names_.back();
        rg::PassAttachment a;
        a.texture = now;
        a.load = r::LoadOp::DontCare;
        a.store = r::StoreOp::Store;
        rg::PassAttachment b = a;
        b.texture = now_aux;
        pass.colors = {a, b};
        pass.reads = {rg::ResourceUse{scene_depth, rg::Access::ShaderRead}, rg::ResourceUse{cloud, rg::Access::ShaderRead}, rg::ResourceUse{depth, rg::Access::ShaderRead},
                      rg::ResourceUse{then, rg::Access::ShaderRead}, rg::ResourceUse{then_aux, rg::Access::ShaderRead}, rg::ResourceUse{params, rg::Access::ShaderRead}};
        if (water.valid()) pass.reads.push_back(rg::ResourceUse{water, rg::Access::ShaderRead});
        if (seen.valid()) pass.reads.push_back(rg::ResourceUse{seen, rg::Access::ShaderRead});
        const r::PipelineHandle pipe = history_pipeline_;
        const std::uint32_t slot = history_fs_.slot("gCloud"), width = hw, height = hh;
        const bool radiance = s.cloud_debug == CloudDebug::Off || s.cloud_debug == CloudDebug::OwnLight;
        const float then_scale = radiance ? static_cast<float>(std::exp2(static_cast<double>(history_ev100_[current_ ^ 1u]) - static_cast<double>(s.cloud_ev100))) : 1.0f;
        pass.execute = [devp, pipe, params, scene_depth, water, side, cloud, depth, seen, then, then_aux, point, linear, slot, width, height, then_scale](rg::PassContext& ctx) {
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, width, height});
            ctx.list.set_pipeline(pipe);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, ctx.buffer(params), 0);
            CloudPush push;
            push.depth = devp->bindless_index(ctx.texture(scene_depth));
            push.cloud = devp->bindless_index(ctx.texture(cloud));
            push.cloud_depth = devp->bindless_index(ctx.texture(depth));
            push.sampler = point;
            push.sky_sampler = linear;
            push.history = devp->bindless_index(ctx.texture(then));
            push.history_aux = devp->bindless_index(ctx.texture(then_aux));
            push.exposure = then_scale;
            if (seen.valid()) push.seen = devp->bindless_index(ctx.texture(seen));
            if (side != 0) { push.water = devp->bindless_index(ctx.texture(water)); push.water_side = side; }
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.draw(3, 1, 0, 0);
        };
        (void)f.graph.add_pass(std::move(pass));
        for (const auto& [id, state] : {std::pair{then, &history_state_[current_ ^ 1u]}, std::pair{then_aux, &aux_state_[current_ ^ 1u]}, std::pair{now, &history_state_[current_]}, std::pair{now_aux, &aux_state_[current_]}}) {
            if (reference && (id.index == now.index || id.index == now_aux.index)) continue;  // transient: this frame's alone
            f.graph.export_resource(id, r::ResourceState::ShaderRead);
            *state = r::ResourceState::ShaderRead;
        }
    }
    Composite c;
    c.graph = &f.graph;
    c.declaration = f.graph.declaration();
    c.pipeline = composite;
    c.over_water = over;
    c.params = params;
    c.scene_depth = scene_depth;
    c.clouds = now;
    c.depth = depth;
    // the composite weighs the history's texels by their scene distance
    c.aux = temporal ? now_aux : rg::TextureId{};
    c.water = water;
    c.motion = motion;
    c.point = point;
    c.slot = motion.valid() ? composite_motion_fs_.slot("gCloud") : composite_fs_.slot("gCloud");
    c.over_water_slot = over_water_fs_.slot("gCloud");
    c.width = f.width;
    c.height = f.height;
    c.exposure = composite_exposure(f.renderer, s.cloud_ev100);
    over_water_ = side != 0 ? c : Composite{};
    names_.emplace_back("weather-clouds-composite");
    rg::PassDesc pass;
    pass.name = names_.back();
    rg::PassAttachment a;
    a.texture = f.color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    pass.colors = {a};
    if (c.motion.valid()) { a.texture = c.motion; pass.colors.push_back(a); }
    pass.reads = {rg::ResourceUse{c.scene_depth, rg::Access::ShaderRead}, rg::ResourceUse{c.clouds, rg::Access::ShaderRead}, rg::ResourceUse{c.depth, rg::Access::ShaderRead},
                  rg::ResourceUse{c.params, rg::Access::ShaderRead}};
    if (c.aux.valid()) pass.reads.push_back(rg::ResourceUse{c.aux, rg::Access::ShaderRead});
    if (side != 0) pass.reads.push_back(rg::ResourceUse{c.water, rg::Access::ShaderRead});
    if (f.fog_light_atlas.valid()) pass.reads.push_back(rg::ResourceUse{f.fog_light_atlas, rg::Access::ShaderRead});
    pass.execute = [devp, c, side](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(c.width), static_cast<float>(c.height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, c.width, c.height});
        draw_composite(*devp, ctx, c, c.pipeline, side);
    };
    (void)f.graph.add_pass(std::move(pass));
    while (names_.size() > 64) names_.pop_front();
}

void CloudFeature::draw_composite(r::Device& dev, rg::PassContext& ctx, const Composite& c, r::PipelineHandle pipeline, std::uint32_t side) {
    ctx.list.set_pipeline(pipeline);
    ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, side == 2u ? c.over_water_slot : c.slot, ctx.buffer(c.params), 0);
    CloudPush push;
    push.depth = dev.bindless_index(ctx.texture(c.scene_depth));
    push.cloud = dev.bindless_index(ctx.texture(c.clouds));
    push.cloud_depth = dev.bindless_index(ctx.texture(c.depth));
    push.sampler = c.point;
    push.history_aux = c.aux.valid() ? dev.bindless_index(ctx.texture(c.aux)) : 0u;
    push.exposure = c.exposure;
    if (side != 0) { push.water = dev.bindless_index(ctx.texture(c.water)); push.water_side = side; }
    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    ctx.list.draw(3, 1, 0, 0);
}

rn::PassDraw CloudFeature::record_over_water(rn::FeatureFrame& f) {
    Composite c = over_water_;
    over_water_ = Composite{};
    if (c.graph != &f.graph || c.declaration != f.graph.declaration() || !c.water.valid() || !c.over_water.valid() || !f.scene_depth.valid()) return {};
    // the camera depth texture: forward-transparent renders into the frame's linear depth in a temporal frame
    c.scene_depth = f.scene_depth;
    rn::PassDraw d;
    d.reads = {rg::ResourceUse{c.scene_depth, rg::Access::ShaderRead}, rg::ResourceUse{c.clouds, rg::Access::ShaderRead}, rg::ResourceUse{c.depth, rg::Access::ShaderRead},
               rg::ResourceUse{c.params, rg::Access::ShaderRead}, rg::ResourceUse{c.water, rg::Access::ShaderRead}};
    if (c.aux.valid()) d.reads.push_back(rg::ResourceUse{c.aux, rg::Access::ShaderRead});
    r::Device* devp = &f.renderer.device();
    d.draw = [devp, c](rg::PassContext& ctx) { draw_composite(*devp, ctx, c, c.over_water, 2u); };
    return d;
}

// The rain: the drops near the camera, the sheets behind them and the splashes where they end, over the reconstructed picture.
enum class RainDraw : std::uint8_t { Drops, Sheets, Splashes, Depth, Lines, PlainSheets, Patches, Count };
constexpr RainDraw kPlainDraws[] = {RainDraw::Lines, RainDraw::PlainSheets, RainDraw::Patches};
static_assert(std::size(kPlainDraws) == std::size(kSheetForms));

RainDraw sheet_draw(std::uint32_t key) {
    const std::uint32_t octave = (key >> 9u) & 7u;
    return octave == 0 ? RainDraw::Lines : octave > 2 ? RainDraw::Patches : RainDraw::PlainSheets;
}

class RainFeature final : public rn::RendererFeature {
public:
    explicit RainFeature(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) { active = false; }
    ~RainFeature() override { release(); }
    [[nodiscard]] std::string_view name() const noexcept override { return "Weather Rain"; }
    [[nodiscard]] bool wanted_by(const rn::RenderSettings& settings) const noexcept override { return settings.effects.precipitation; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterReconstruction; }  // a drop is somewhere else in the next frame: no history holds it
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    [[nodiscard]] rn::SceneLightNeed takes_scene_light() const noexcept override { return shared_->rain ? rn::SceneLightNeed::Lists : rn::SceneLightNeed::None; }  // a glint of every lamp
    void record(rn::FeatureFrame& f) override;
    // the pipelines asked for, before the first rain too, so the frame the rain starts in builds none; true once they stand
    bool ready(rn::Renderer& r) {
        device_ = &r.device();
        const auto build = [this, dev = device_] { make_all(*dev); };
        if (!build_.ready(*device_, build)) {
            if (!r.whole_frames()) return false;
            const core::LoadWait load_wait("the rain's pipelines");
            build_.wait();
        }
        if (!build_.done()) return false;
        shared_->rain_pipelines = static_cast<std::uint32_t>(std::count_if(pipelines_.begin(), pipelines_.end(), [](r::PipelineHandle p) { return p.valid(); }))
                                + (find_pipe_.valid() ? 1u : 0u) + (light_pipe_.valid() ? 1u : 0u) + (order_pipe_.valid() ? 1u : 0u);
        return ok_;
    }
    // the census': made on its thread, in a feature no frame draws with
    void warm(r::Device& dev) {
        device_ = &dev;
        make_all(dev);
    }
private:
    // the build's own thread runs these: the frame reads nothing they write before build_ is done
    bool make(r::Device& dev);
    void make_all(r::Device& dev) {
        if (!make(dev)) return;
        for (const RainDraw what : {RainDraw::Drops, RainDraw::Sheets, RainDraw::Splashes}) (void)pipeline(dev, what);
        if (light_pipe_.valid()) {
            (void)pipeline(dev, RainDraw::Depth);
            for (RainDraw draw : kPlainDraws) (void)pipeline(dev, draw);
        }
    }
    r::PipelineHandle pipeline(r::Device& dev, RainDraw what);
    void release() {
        build_.reset();
        if (device_ == nullptr) return;
        for (r::PipelineHandle& p : pipelines_) { if (p.valid()) device_->destroy(p); p = {}; }
        if (find_pipe_.valid()) device_->destroy(find_pipe_);
        if (light_pipe_.valid()) device_->destroy(light_pipe_);
        if (order_pipe_.valid()) device_->destroy(order_pipe_);
        find_pipe_ = {};
        light_pipe_ = {};
        order_pipe_ = {};
    }
    std::shared_ptr<Shared> shared_;
    r::Device* device_ = nullptr;  // the frame's: the build does not write it
    bool tried_ = false, ok_ = false;
    std::array<Shader, 4> vs_;  // by RainDraw
    static constexpr std::size_t kDraws = static_cast<std::size_t>(RainDraw::Count);
    std::array<Shader, kDraws> fs_;  // splashes use the drops' fragment
    Shader find_drops_, light_drops_, order_drops_;
    r::PipelineHandle find_pipe_{}, light_pipe_{}, order_pipe_{};
    std::array<r::PipelineHandle, kDraws> pipelines_{};
    std::array<bool, kDraws> asked_{};
    RainSeen seen_;
    std::deque<std::string> names_;
    // the wind's way so far in metres on the presentation clock, the world it blows in, and each camera's last place
    RainTravel travel_;
    struct Track { double position[3] = {0, 0, 0}, at = -1; float velocity[3] = {0, 0, 0}; };
    std::unordered_map<std::uint64_t, Track> tracks_;
    r::OffFrameBuild build_;  // last: destroyed first, so a build the worker runs ends before the members it fills
};

bool RainFeature::make(r::Device& dev) {
    if (tried_) return ok_;
    tried_ = true;
    std::string error;
    const auto stage = [&](const WeatherStage& w, Shader& out) { return compile(dev, w.file, w.entry, w.stage, out, error); };
    const bool share = share_drop_light(dev);
    if (!stage(share ? kDrawDrops : kRainStages[0], vs_[0]) || !stage(kRainStages[1], fs_[0]) || !stage(kRainStages[2], vs_[1]) || !stage(kRainStages[3], fs_[1]) ||
        (share && (!stage(kFindDrops, find_drops_) || !stage(kLightDrops, light_drops_) || !stage(kOrderDrops, order_drops_) || !stage(kRainTriangle, vs_[3]) || !stage(kRainDepth, fs_[3])))) {
        core::emit(core::Severity::Error, "weather", "the rain's shaders did not build: " + error);
        return false;
    }
    if (share) {
        for (std::size_t i = 0; i < std::size(kPlainDraws); ++i) {
            if (!stage(kSheetForms[i], fs_[static_cast<std::size_t>(kPlainDraws[i])])) {
                core::emit(core::Severity::Error, "weather", "the rain's sheets did not build: " + error);
                return false;
            }
        }
        r::ComputePipelineDesc cd;
        cd.compute = find_drops_.object.get();
        cd.name = "weather-rain-find";
        find_pipe_ = dev.create_compute_pipeline(cd);
        cd.compute = light_drops_.object.get();
        cd.name = "weather-rain-light";
        light_pipe_ = dev.create_compute_pipeline(cd);
        cd.compute = order_drops_.object.get();
        cd.name = "weather-rain-order";
        order_pipe_ = dev.create_compute_pipeline(cd);
        if (!find_pipe_.valid() || !light_pipe_.valid() || !order_pipe_.valid()) {
            core::emit(core::Severity::Error, "weather", "the drops' selection, lighting or ordering pipeline did not build");
            return false;
        }
    }
    if (!stage(kSplashStage, vs_[2])) core::emit(core::Severity::Error, "weather", "the rain's splashes did not build: " + error);
    ok_ = true;
    return true;
}

r::PipelineHandle RainFeature::pipeline(r::Device& dev, RainDraw what) {
    const std::size_t which = static_cast<std::size_t>(what);
    const bool plain = what >= RainDraw::Lines;
    const Shader& vertex = vs_[plain ? 1 : which];
    const Shader& fragment = fs_[what == RainDraw::Splashes ? 0 : which];
    if (vertex.object == nullptr || fragment.object == nullptr) return {};
    r::PipelineHandle& pipe = pipelines_[which];
    if (!std::exchange(asked_[which], true)) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vertex.object.get();
        pd.fragment = fragment.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA16Float;
        // a drop hides what is behind it by the share it covers
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = r::BlendFactor::One;
        pd.blend[0].dst_color = r::BlendFactor::OneMinusSrcAlpha;
        pd.blend[0].src_alpha = r::BlendFactor::Zero;
        pd.blend[0].dst_alpha = r::BlendFactor::One;
        pd.samples = 1;
        if (light_pipe_.valid()) {
            pd.depth_format = r::Format::D32Float;
            if (what == RainDraw::Depth) {
                pd.blend[0].enabled = false;
                pd.blend[0].write_mask = 0;
                pd.depth.test = pd.depth.write = true;
                pd.depth.compare = r::CompareOp::Always;
            } else if (what == RainDraw::Sheets || plain) {
                pd.depth.test = true;
                pd.depth.compare = rn::camera_depth(dev).nearer_equal();
            } else if (what == RainDraw::Drops) {
                pd.topology = r::PrimitiveTopology::TriangleStrip;
            }
        }
        constexpr const char* kNames[] = {"weather-rain", "weather-rain-sheets", "weather-rain-splash", "weather-rain-depth", "weather-rain-lines", "weather-rain-sheets-plain", "weather-rain-patches"};
        static_assert(std::size(kNames) == kDraws);
        pd.name = kNames[which];
        pipe = dev.create_graphics_pipeline(pd);
        if (!pipe.valid()) core::emit(core::Severity::Error, "weather", "the rain's pipeline did not build");
    }
    return pipe;
}

Vec3 rain_wind(const ResolvedWeather& w, double seconds, const GustPlace& scene, const WindWay& way, Vec3 eye, const rn::FrameOverride::GustGround& ground);

// source: own, manual 38 "Rain"
bool lamp_near_drops(const rn::Renderer& renderer, Vec3 eye) {
    for (const rn::ExtractedLight& lamp : renderer.lights()) {
        if (lamp.light.kind == rn::LightKind::Directional) continue;
        const Vec3 at = lamp.position;
        const float x = at.x - eye.x, y = at.y - eye.y, z = at.z - eye.z;
        const float reach = kDropKinds.back().reach + std::abs(lamp.light.range) + 0.01f;
        if (x * x + y * y + z * z <= reach * reach) return true;
    }
    return false;
}

// Fog rays follow the raster frustum's sides but have their own near and far ends.
// source: own, manual 38 "Rain"
bool rain_glow(const rn::FeatureFrame& f, Vec3 eye) {
    if (!f.fog_light_atlas.valid()) return false;
    const rn::Frustum rays = rn::Frustum::from(f.projection * f.view);
    for (const rn::ExtractedLight& lamp : f.renderer.lights()) {
        if (lamp.light.kind == rn::LightKind::Directional || lamp.light.fog_scatter <= 0) continue;
        const Vec3 at = lamp.position;
        const float x = at.x - eye.x, y = at.y - eye.y, z = at.z - eye.z;
        const float radius = lamp.light.range + 0.01f * rn::kFogLightsFar;
        const float reach = rn::kFogLightsFar + radius;
        if (x * x + y * y + z * z > reach * reach) continue;
        bool outside = false;
        for (int k = 0; k < 4; ++k) {
            const float* p = rays.planes[k];
            if (p[0] * x + p[1] * y + p[2] * z < -radius) outside = true;
        }
        if (!outside) return true;
    }
    return false;
}

void RainFeature::record(rn::FeatureFrame& f) {
    const Shared& s = *shared_;
    if (f.renderer.water_frame().under.lens == rn::WaterLens::Under) return;  // no rain falls through the water
    // off the frame the first build, with the pipelines, runs on the lazy pipelines' worker: rain comes with a later frame
    if (!s.rain || f.camera.camera.orthographic || !ready(f.renderer)) return;
    // the rain takes this camera's place: the weather there and the most rain around it, each drop the rain where it falls
    const core::Vec3d wo = f.renderer.world_origin_double();
    const schema::Vec3d world_cam{static_cast<double>(f.camera.world.m[12]) + wo.x, static_cast<double>(f.camera.world.m[13]) + wo.y, static_cast<double>(f.camera.world.m[14]) + wo.z};
    const ResolvedWeather here = s.zone_count > 0 ? blend_zones_world(s.outside, s.zones, world_cam) : s.outside;
    const float amount = rain_around(s.rain_sky, world_cam, kDropKinds.back().reach);
    const Vec3 wind = s.zone_count > 0 ? rain_wind(here, s.seconds, s.gust_place, s.way, world_basis(f.camera.world, f.renderer.render_origin()).position, f.renderer.frame_override().gust_ground) : Vec3{s.wind[0], s.wind[1], s.wind[2]};
    JAGE_PROFILE_ZONE("weather.render.rain", "weather");
    r::Device& dev = f.renderer.device();
    const Basis cam = basis_of(f.camera.world);
    const bool glow = rain_glow(f, cam.position), plain = light_pipe_.valid() && s.zone_count == 0 && !glow;
    if (plain) {
        for (RainDraw draw : kPlainDraws) if (!pipeline(dev, draw).valid()) return;
    } else if (!pipeline(dev, RainDraw::Sheets).valid()) return;
    const r::PipelineHandle pipe = pipeline(dev, RainDraw::Drops), splash_pipe = pipeline(dev, RainDraw::Splashes);
    const r::PipelineHandle depth_pipe = light_pipe_.valid() ? pipeline(dev, RainDraw::Depth) : r::PipelineHandle{};
    if (!pipe.valid() || (light_pipe_.valid() && !depth_pipe.valid())) return;
    // the rain begins within a quarter of the clouds above their underside: a camera over them sees none
    const CloudSky over = s.sky_of(s.outside, s.zones);
    CloudSky even = over;
    even.ground = nullptr;
    even.weather.cloud_spread = 0;
    const auto rx = world_cam.x, rz = world_cam.z;
    const bool uneven = !s.cloud_field && (s.ground != nullptr || s.outside.cloud_spread > 0);
    const float under = here.cloud_altitude + (uneven ? cloud_base_at(over, rx, rz) - cloud_base_at(even, rx, rz) : 0.0f), band = std::max(1.0f, 0.25f * s.outside.cloud_thickness);
    const std::span<const RainImpacts::Splash> splashes = s.rain_hits && splash_pipe.valid() ? std::span<const RainImpacts::Splash>(s.impacts.splashes()) : std::span<const RainImpacts::Splash>{};
    // The reconstructed view has no jitter, and its culling projection still has forward depth.
    const auto depth_order = rn::camera_depth(dev);
    const auto& lens = f.camera.camera;
    const rn::Mat4 projection = f.temporal ? depth_order.projection(f.cull_projection, lens.near_plane, lens.far_plane, lens.orthographic) : f.projection;
    const rn::Mat4 vp = projection * f.view;
    RainParams p{};
    std::memcpy(p.view_projection, vp.m, 64);
    set4(p.camera, cam.position.x, cam.position.y, cam.position.z, lamp_near_drops(f.renderer, cam.position) ? 1.0f : 0.0f);
    const schema::Vec3& origin = f.renderer.render_origin();
    // the drops' way so far: a gust moves them from where they are (a jump of the clock or another world starts it anew)
    const double blown[2] = {static_cast<double>(wind.x * kRainDrift), static_cast<double>(wind.z * kRainDrift)};
    travel_.advance(f.world.id(), f.settings, s.seconds, blown);
    // the camera's velocity over its last frame: none on its first, after a cut or a pause of the picture
    const double place[3] = {world_cam.x, world_cam.y, world_cam.z};
    if (tracks_.size() > 64) tracks_.clear();
    Track& track = tracks_[f.camera.entity];
    const double since = s.seconds - track.at;
    if (!f.history || since != 0) {
        const double step[3] = {place[0] - track.position[0], place[1] - track.position[1], place[2] - track.position[2]};
        const bool moved = f.history && track.at >= 0 && since > 1e-4 && since < 0.25 && step[0] * step[0] + step[1] * step[1] + step[2] * step[2] < 2500.0;
        for (int k = 0; k < 3; ++k) { track.velocity[k] = moved ? static_cast<float>(step[k] / since) : 0.0f; track.position[k] = place[k]; }
        track.at = s.seconds;
    }
    set4(p.camera_motion, track.velocity[0], track.velocity[1], track.velocity[2], 0);
    set4(p.wind, static_cast<float>(blown[0]), 0, static_cast<float>(blown[1]), kRainShutter);
    // what of the rain this camera sees, whichever origin its picture has: the lattices are the world's
    RainView view;
    view.frustum = rn::Frustum::from(vp);
    view.eye[0] = world_cam.x; view.eye[1] = world_cam.y; view.eye[2] = world_cam.z;
    view.origin[0] = wo.x; view.origin[1] = wo.y; view.origin[2] = wo.z;
    view.seconds = s.seconds;
    view.carried[0] = travel_.metres[0]; view.carried[1] = travel_.metres[1];
    view.seed = static_cast<std::uint32_t>(s.seed);
    view.rain = std::clamp(amount, 0.0f, 1.0f);
    view.density = std::clamp(s.rain_density, 0.0f, 1.0f);
    view.top = static_cast<double>(under) + static_cast<double>(band);
    view.sky = &s.rain_sky;
    if (s.rain_drops && view.density > 0) see_rain(view, seen_);
    else seen_ = {};
    shared_->rain_drawn = seen_.count;
    if (seen_.drops.empty() && seen_.sheets.empty() && splashes.empty()) return;
    set4(p.density, std::max(view.density, 1e-3f), kRainShown, std::clamp(s.outside.rain, 0.0f, 1.0f), static_cast<float>(kSheetWhole));
    for (std::size_t k = 0; k < kDropKinds.size(); ++k) {
        const DropKind& d = kDropKinds[k];
        set4(p.kind[k], d.side, d.from_mm, d.to_mm, static_cast<float>(drop_fall(0.5 * static_cast<double>(d.from_mm + d.to_mm))));
        p.reach[k / 4][k % 4] = d.reach;
    }
    set4(p.kind[7], 0, 0, 0, static_cast<float>(kSheetFall));
    set4(p.sheet, kSheetSide, kSheetFrom, kSheetFirst, kSheetLast);
    set4(p.origin, origin.x, origin.y, origin.z, 0);
    set4(p.deck, static_cast<float>(static_cast<double>(under) - f.renderer.scene_origin_flat().y), 1.0f / band, std::max(s.impacts.reach, 0.01f), 0);
    // a drop ends at the roof the map from above holds under its foot, whichever camera looks; the bias clears the roof's own surface
    const rn::OverheadMap& above = f.renderer.overhead_map();
    const rg::TextureId overhead = above.valid ? f.renderer.overhead_texture() : rg::TextureId{};
    if (overhead.valid()) above.rows(origin, 0.1f, &p.overhead[0][0]);
    set4(p.target, static_cast<float>(f.width), static_cast<float>(f.height), 1.0f / static_cast<float>(f.width), 1.0f / static_cast<float>(f.height));
    const r::TextureDesc depth_size = f.graph.texture_desc(f.linear_depth);
    set4(p.lens, static_cast<float>(f.height) * 0.5f * f.projection.m[5], static_cast<float>(depth_size.width) / static_cast<float>(f.width), f.camera.camera.far_plane, static_cast<float>(depth_size.height) / static_cast<float>(f.height));
    // Bound z - slope * w towards the far plane over all sheet corners, including roundoff.
    const float slope = -projection.m[10];
    float bound = vp.m[14] - slope * vp.m[15];
    const float coords[4] = {cam.position.x, cam.position.y, cam.position.z, 1};
    for (int k = 0; k < 4; ++k) {
        const float span = k == 3 ? 1.0f : std::abs(coords[k]) + 2.0f * kSheetReach;
        const float z = vp.m[4 * k + 2], w = slope * vp.m[4 * k + 3];
        if (k != 3) bound += depth_order.bias(span * std::abs(z - w));
        bound += depth_order.bias(span * (std::abs(z) + std::abs(w)) * (16 * std::numeric_limits<float>::epsilon()));
    }
    set4(p.zones, static_cast<float>(s.zone_count), glow ? 1.0f : 0.0f, slope, bound);
    for (std::uint32_t i = 0; i < s.zone_count; ++i) p.zone[i] = s.zone_records[i];
    const rg::BufferId params = f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-rain-params");
    std::vector<rg::BufferId> blocks;
    for (std::size_t first = 0; first < splashes.size(); first += kSplashBlock) {
        SplashParams block{};
        for (std::size_t k = 0; k < std::min<std::size_t>(kSplashBlock, splashes.size() - first); ++k) {
            const RainImpacts::Splash& hit = splashes[first + k];
            float* to = block.impact[k];
            for (int c = 0; c < 3; ++c) to[c] = static_cast<float>(hit.position[c] - static_cast<double>(c == 0 ? origin.x : c == 1 ? origin.y : origin.z));
            to[3] = static_cast<float>(s.seconds - hit.born);
            to[4] = hit.normal.x; to[5] = hit.normal.y; to[6] = hit.normal.z;
            to[7] = static_cast<float>((hit.seed & 0xFFFFFu) + 1u) * (hit.water ? -1.0f : 1.0f);
        }
        blocks.push_back(f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&block), sizeof block), "weather-rain-splashes"));
    }
    // the cells of a kind, a block of them a draw
    struct Cells { rg::BufferId block; std::uint32_t count; RainDraw draw; };
    const auto cells_of = [&]<class Block>(const std::vector<RainCell>& cells) {
        std::vector<Cells> drawn;
        for (std::size_t first = 0; first < cells.size();) {
            Block block{};
            std::uint32_t many = static_cast<std::uint32_t>(std::min(std::size(block.cell), cells.size() - first));
            RainDraw draw = RainDraw::Drops;
            if constexpr (requires { block.lattice; }) {
                draw = plain ? sheet_draw(cells[first].key) : RainDraw::Sheets;
                if (plain) while (many > 1 && sheet_draw(cells[first + many - 1].key) != draw) --many;
            }
            std::memcpy(block.cell, cells.data() + first, many * sizeof(RainCell));
            if constexpr (requires { block.lattice; }) {
                for (std::uint32_t k = 0; k < many; ++k)
                    if (((block.cell[k].key >> 9) & 7u) != 0) sheet_lattice(block.cell[k].key, block.lattice[k]);
            }
            drawn.push_back({f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&block), sizeof block), "weather-rain-cells"), many, draw});
            first += many;
        }
        return drawn;
    };
    std::vector<Cells> drop_cells, sheet_cells = cells_of.operator()<RainSheetBlock>(seen_.sheets);
    if (!light_pipe_.valid()) drop_cells = cells_of.operator()<RainCellBlock>(seen_.drops);
    names_.emplace_back("weather-rain");
    rg::PassDesc pass;
    pass.name = names_.back();
    // the reconstructed picture is the next frame's history: the rain falls over a copy
    if (f.temporal) f.color = f.renderer.copy_color(f, "weather-rain-scene");
    rg::PassAttachment a;
    a.texture = f.color;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    pass.colors = {a};
    if (depth_pipe.valid()) {
        r::TextureDesc td;
        td.width = f.width;
        td.height = f.height;
        td.format = r::Format::D32Float;
        td.usage = r::TextureUsage::DepthStencil;
        td.name = "weather-rain-depth";
        pass.depth.texture = f.graph.create_texture(td);
        pass.depth.clear_depth = depth_order.clear();
        pass.depth.store = r::StoreOp::DontCare;
    }
    const rg::TextureId scene_depth = f.linear_depth;
    pass.reads = {rg::ResourceUse{scene_depth, rg::Access::ShaderRead}, rg::ResourceUse{params, rg::Access::ShaderRead}};
    for (const rg::BufferId b : blocks) pass.reads.push_back(rg::ResourceUse{b, rg::Access::ShaderRead});
    for (const auto* cells : {&drop_cells, &sheet_cells})
        for (const Cells& c : *cells) pass.reads.push_back(rg::ResourceUse{c.block, rg::Access::ShaderRead});
    // the drops are lit as the scene is
    bool held = false;
    for (const rg::ResourceUse& u : f.renderer.scene_light_reads()) {
        pass.reads.push_back(u);
        held = held || u.resource.index == overhead.index;
    }
    if (overhead.valid() && !held) pass.reads.push_back(rg::ResourceUse{overhead, rg::Access::ShaderRead});
    const std::uint32_t overhead_size = above.size;
    // the weather map says where the rain of single clouds falls; a texture slots device binds only what a pass names
    const std::uint32_t map_index = s.showers.from_clouds > 0 ? s.showers.map : 0u, map_sampler = f.renderer.sampler_index(true, false);
    const std::uint32_t land_index = map_index != 0 ? core::saturate_cast<std::uint32_t>(s.showers.land[3][3]) : 0u;
    const bool slots = dev.capabilities().binding == r::BindingModel::TextureSlots;
    const std::array<r::TextureHandle, 2> maps{slots && map_index != 0 ? f.renderer.texture_handle(s.cloud_map) : r::TextureHandle{}, slots && land_index != 0 ? f.renderer.texture_handle(s.cloud_ground) : r::TextureHandle{}};
    const std::uint32_t width = f.width, height = f.height, hits = static_cast<std::uint32_t>(splashes.size());
    r::Device* devp = &dev;
    const rn::Renderer* scene = &f.renderer;
    rg::BufferId drops{}, cells{}, order{}, args{};
    const auto groups = static_cast<std::uint32_t>(seen_.drops.size());
    if (light_pipe_.valid() && groups > 0) {
        const auto bytes = std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(seen_.drops.data()), seen_.drops.size() * sizeof(RainCell));
        cells = f.graph.import_buffer(f.renderer.upload_frame_buffer(bytes, r::BufferUsage::Storage, "weather-drop-cells"), r::ResourceState::Common, "weather-drop-cells");
        pass.reads.push_back({cells, rg::Access::ShaderRead});
        const auto storage = [&](std::uint64_t size, const char* name, std::uint32_t extra = 0) {
            r::BufferDesc bd;
            bd.usage = r::BufferUsage::Storage | extra;
            bd.size = size;
            bd.name = name;
            return f.graph.create_buffer(bd);
        };
        const std::size_t count = seen_.drops.size() * kDropBlock;
        drops = storage(count * 3 * 4 * sizeof(float), "weather-lit-drops");
        const rg::BufferId masks = storage(groups * sizeof(std::uint32_t), "weather-drop-masks");
        order = storage((count + 1) * sizeof(std::uint32_t), "weather-drop-order");
        args = storage(8 * sizeof(std::uint32_t), "weather-drop-draw", r::BufferUsage::Indirect);
        rg::PassDesc find;
        find.name = "weather-rain-find";
        find.reads = {{params, rg::Access::ShaderRead}, {cells, rg::Access::ShaderRead}};
        if (overhead.valid()) find.reads.push_back({overhead, rg::Access::ShaderRead});
        find.writes = {{masks, rg::Access::ShaderWrite}};
        find.execute = [this, params, overhead, overhead_size, cells, groups, masks](rg::PassContext& ctx) {
            ctx.list.set_pipeline(find_pipe_);
            const RainPush push{0, overhead.valid() ? ctx.device.bindless_index(ctx.texture(overhead)) : 0xFFFFFFFFu, overhead_size, 0, 0, 0, {}};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, find_drops_.slot("gRain"), ctx.buffer(params), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, find_drops_.slot("gDropCells"), ctx.buffer(cells), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, find_drops_.slot("gMasksOut"), ctx.buffer(masks), 0);
            ctx.list.dispatch(groups, 1, 1);
        };
        (void)f.graph.add_pass(std::move(find));
        rg::PassDesc compact;
        compact.name = "weather-rain-order";
        compact.reads = {{masks, rg::Access::ShaderRead}};
        compact.writes = {{order, rg::Access::ShaderWrite}, {args, rg::Access::ShaderWrite}};
        compact.execute = [this, masks, order, args, groups](rg::PassContext& ctx) {
            ctx.list.set_pipeline(order_pipe_);
            const std::uint32_t push[4] = {groups, 0, 0, 0};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, order_drops_.slot("gMasks"), ctx.buffer(masks), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, order_drops_.slot("gOrderOut"), ctx.buffer(order), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, order_drops_.slot("gDrawOut"), ctx.buffer(args), 0);
            ctx.list.dispatch((groups + 127u) / 128u, 1, 1);
        };
        (void)f.graph.add_pass(std::move(compact));
        rg::PassDesc light;
        light.name = "weather-rain-light";
        light.reads = {{params, rg::Access::ShaderRead}, {cells, rg::Access::ShaderRead}, {order, rg::Access::ShaderRead}, {args, rg::Access::IndirectArgument}};
        for (const rg::ResourceUse& u : f.renderer.scene_light_reads()) light.reads.push_back(u);
        light.writes = {{drops, rg::Access::ShaderWrite}};
        light.execute = [this, scene, lit = f.renderer.scene_lighting(), params, map_index, map_sampler, land_index, drops, cells, order, args](rg::PassContext& ctx) {
            ctx.list.set_pipeline(light_pipe_);
            scene->declare_scene_lighting(ctx.list, lit);
            scene->bind_scene_lighting(ctx.list, lit, light_drops_.bindings);
            const RainPush push{0, 0xFFFFFFFFu, 0, map_index, map_sampler, land_index, {}};
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, light_drops_.slot("gRain"), ctx.buffer(params), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, light_drops_.slot("gDropCells"), ctx.buffer(cells), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, light_drops_.slot("gOrder"), ctx.buffer(order), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, light_drops_.slot("gDropOut"), ctx.buffer(drops), 0);
            ctx.list.dispatch_indirect(ctx.buffer(args), 16);
        };
        (void)f.graph.add_pass(std::move(light));
        pass.reads.push_back({drops, rg::Access::ShaderRead});
        pass.reads.push_back({order, rg::Access::ShaderRead});
        pass.reads.push_back({args, rg::Access::IndirectArgument});
    }
    pass.execute = [this, scene, maps, map_index, land_index, map_sampler, lit = f.renderer.scene_lighting(), devp, pipe, splash_pipe, depth_pipe, params, scene_depth, overhead, overhead_size, width, height, hits, drops, cells, order, args, blocks = std::move(blocks), drop_cells = std::move(drop_cells), sheet_cells = std::move(sheet_cells)](rg::PassContext& ctx) {
        scene->declare_scene_lighting(ctx.list, lit);
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, width, height});
        const RainPush push{devp->bindless_index(ctx.texture(scene_depth)), overhead.valid() ? devp->bindless_index(ctx.texture(overhead)) : 0xFFFFFFFFu, overhead_size, map_index, map_sampler, land_index, {}};
        for (const r::TextureHandle& map : maps) if (map.valid()) ctx.list.use_resources(std::span<const r::TextureHandle>(&map, 1), {});
        const auto begin = [&](r::PipelineHandle with, const Shader& vertex, const Shader& fragment) {
            ctx.list.set_pipeline(with);
            for (const Shader* s : {&vertex, &fragment}) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s->slot("gRain"), ctx.buffer(params), 0);
            scene->bind_scene_lighting(ctx.list, lit, vertex.bindings);
            scene->bind_scene_lighting(ctx.list, lit, fragment.bindings);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        };
        if (!sheet_cells.empty()) {
            if (depth_pipe.valid()) {
                begin(depth_pipe, vs_[3], fs_[3]);
                ctx.list.draw(3, 1, 0, 0);
            }
            RainDraw previous = RainDraw::Count;
            for (const Cells& c : sheet_cells) {
                const auto index = static_cast<std::size_t>(c.draw);
                const Shader& sheet = fs_[index];
                if (std::exchange(previous, c.draw) != c.draw) begin(pipelines_[index], vs_[1], sheet);
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, sheet.slot("gSheets"), ctx.buffer(c.block), 0);
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, vs_[1].slot("gSheets"), ctx.buffer(c.block), 0);
                ctx.list.draw(6, c.count, 0, 0);
            }
        }
        if (drops.valid()) {
            begin(pipe, vs_[0], fs_[0]);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, vs_[0].slot("gDropCells"), ctx.buffer(cells), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, vs_[0].slot("gDrops"), ctx.buffer(drops), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, vs_[0].slot("gOrder"), ctx.buffer(order), 0);
            ctx.list.draw_indirect(ctx.buffer(args), 0, 1, 16);
        } else if (!drop_cells.empty()) {
            begin(pipe, vs_[0], fs_[0]);
            for (const Cells& c : drop_cells) {
                ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, vs_[0].slot("gCells"), ctx.buffer(c.block), 0);
                ctx.list.draw(6 * kDropBlock, c.count, 0, 0);
            }
        }
        if (hits == 0) return;
        begin(splash_pipe, vs_[2], fs_[0]);
        std::uint32_t left = hits;
        for (const rg::BufferId b : blocks) {
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, vs_[2].slot("gSplash"), ctx.buffer(b), 0);
            ctx.list.draw(kSplashVertices, std::min(left, kSplashBlock), 0, 0);
            left -= std::min(left, kSplashBlock);
        }
    };
    (void)f.graph.add_pass(std::move(pass));
    while (names_.size() > 64) names_.pop_front();
}

// what a fog layer of `depth` along a body leaves above height y
double layer_left(double depth, double y, double height) { return depth * std::exp(-y / height); }
// a transmittance t at `from` lifted to `to` (the layer between taken out) in the log, so a body deep in the layer gives 0, never inf
Vec3 lifted_through(Vec3 t, double depth, double from, double to, float e, double height) {
    const double g = depth > 0 ? layer_left(depth, from, height) - layer_left(depth, to, height) : 0.0;
    const auto one = [&](float c) { return c > 0 ? static_cast<float>(std::min(1.0, std::exp(std::log(static_cast<double>(c)) + g))) * e : 0.0f; };
    return Vec3{one(t.x), one(t.y), one(t.z)};
}

// What the source presents each frame: the sky table, the sun, the fog, and what the features draw.
class SkySource final : public rn::ProceduralSource {
public:
    explicit SkySource(rn::Renderer& r) : renderer_(r), shared_(std::make_shared<Shared>()), mist_(std::make_shared<detail::MistFrame>()) { (void)features(r); }
    ~SkySource() override {
        if (pending_) jobs::wait(pending_->done);  // every row it submitted
        if (lut_ != 0) (void)renderer_.destroy_texture(lut_);
        if (lut_air_ != 0) (void)renderer_.destroy_texture(lut_air_);
        if (lut_ambient_ != 0) (void)renderer_.destroy_texture(lut_ambient_);
        if (milky_way_ != 0) (void)renderer_.destroy_texture(milky_way_);
        if (map_ != 0) (void)renderer_.destroy_texture(map_);
        if (relief_ != 0) (void)renderer_.destroy_texture(relief_);
        if (mean_ != 0) (void)renderer_.destroy_texture(mean_);
        renderer_.frame_override() = rn::FrameOverride{};
        renderer_.request_overhead({});
        renderer_.set_sky_deck({});
        (void)renderer_.remove_feature("Weather Cloud Shadows");
        (void)renderer_.remove_feature("Weather Clouds");
        (void)renderer_.remove_feature("Weather Rain");
        (void)renderer_.remove_feature(detail::kMistFeatureName);
    }
    void begin_frame(rn::Renderer& r, ecs::World& world, const rn::RenderSettings& settings) override;
    void collect(rn::Renderer& r, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) override { (void)r; (void)view; (void)out; }
    [[nodiscard]] bool draws_nothing(ecs::World& world) const override { return find_weather(world) == nullptr && find_sky(world) == nullptr && !has_regions(world); }
    [[nodiscard]] bool unsettled() const noexcept override { return unsettled_ || fade_left_ > 0 || shared_->pipeline_waits || mist_->waits || shared_->shadow_share < 1; }
    void prepare_view(rn::Renderer& r, const rn::ExtractedCamera& camera) override;
    void record(rn::Renderer& r, const rn::ProceduralView& view, std::vector<rg::ResourceUse>& reads) override { (void)r; (void)view; (void)reads; }
    [[nodiscard]] std::vector<RainImpact> impacts() const { return shared_->impacts.frame(); }
    void set_cloud_debug(CloudDebug mode) { shared_->cloud_debug = mode; }
    void set_cloud_spans(bool on) { shared_->cloud_whole_rays = !on; }
    void empty_cloud_tiles(double x, double z, double metres) {
        shared_->cloud_empty_at[0] = x;
        shared_->cloud_empty_at[1] = z;
        shared_->cloud_empty_at[2] = std::max(metres, 0.0);
    }
    void set_cloud_full_resolution(bool full) { shared_->cloud_full_resolution = full; }
    void set_cloud_reference(bool on) { shared_->cloud_reference = on; }
    void set_cloud_whole_form(bool on) { shared_->cloud_whole_form = on; }
    void set_cloud_march_groups(bool on) { shared_->cloud_drawn_march = !on; }
    void set_fog(bool on) { shared_->fog_off = !on; }
    void reset_cloud_history() {
        ++shared_->cloud_resets;
        ++shared_->still_resets;
    }
    // the CPU's table (or its air) for the last GPU build's inputs, display units, rgb
    [[nodiscard]] bool cpu_reference(std::vector<float>& rgb, bool air) const {
        if (!stats_.gpu_tables || !gpu_request_.tables) return false;
        const rn::GpuSkyTables::Request& q = gpu_request_;
        constexpr std::uint32_t W = AtmosphereTables::kViewW, H = AtmosphereTables::kViewH;
        rgb.assign(std::size_t{W} * H * 3, 0.0f);
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{"weather.sky_view_reference", "weather", H, 4, [&](std::size_t b, std::size_t e) {
            for (std::size_t y = b; y < e; ++y) {
                for (std::uint32_t x = 0; x < W; ++x) {
                    Vec3 a{};
                    const Vec3 v = sky_view_texel(*q.tables, q.frame, q.first_illuminance, q.second_illuminance, q.shade, q.airglow, x, static_cast<std::uint32_t>(y), &a);
                    const Vec3 l = air ? a : v;
                    float* o = rgb.data() + (y * W + x) * 3;
                    o[0] = l.x * q.scale; o[1] = l.y * q.scale; o[2] = l.z * q.scale;
                }
            }
        }, &done, nullptr, false});
        jobs::wait(done);
        return true;
    }
    [[nodiscard]] RenderStats stats() const {
        RenderStats s = stats_;
        s.rain_streaks = stats_.rain ? shared_->rain_drawn : 0;
        s.weather_zones = shared_->zone_count;
        s.rain_pipelines = shared_->rain_pipelines;
        const RainImpacts& hits = shared_->impacts;
        s.rain_impact_rate = hits.rate;
        s.rain_impacts = static_cast<std::uint32_t>(hits.frame().size());
        s.rain_impacts_water = hits.on_water;
        s.rain_decals = hits.decals;
        s.rain_splashes = static_cast<std::uint32_t>(hits.splashes().size());
        s.rain_impacts_total = hits.total;
        s.rain_decals_total = hits.decals_total;
        s.rain_impacts_ms = hits.cpu_ms;
        s.cloud_history_frames = stats_.volumetric_clouds ? shared_->cloud_history_frames : 0;
        s.cloud_ev100 = shared_->cloud_ev100;
        s.table_ev100 = shared_->table_ev100;
        s.cloud_span = stats_.volumetric_clouds ? shared_->cloud_span : 0;
        s.cloud_history_span = stats_.volumetric_clouds ? std::min(std::max(1u, shared_->cloud_history_span), std::max(1u, shared_->cloud_span)) : 0;
        s.cloud_steps = stats_.volumetric_clouds ? shared_->cloud_steps : 0;
        s.cloud_march_form = stats_.volumetric_clouds ? shared_->march_form : 0;
        s.cloud_march_groups = stats_.volumetric_clouds ? shared_->march_groups : 0;
        s.cloud_detail = stats_.volumetric_clouds && shared_->cloud_detail;
        s.cloud_near = stats_.volumetric_clouds && shared_->cloud_near_drew;
        s.cloud_alto = stats_.volumetric_clouds && shared_->alto_steps > 0 && shared_->alto_cover > 0;
        s.cloud_cirrus = stats_.volumetric_clouds && shared_->cirrus_steps > 0 && shared_->cirrus_cover > 0;
        s.cloud_far_deck = stats_.volumetric_clouds && shared_->far_deck;
        s.cloud_shadow = (stats_.volumetric_clouds || stats_.layer_clouds) && shared_->shadow_read ? shared_->shadow_size : 0u;
        s.layer_shadow_draws = shared_->layer_shadow_draws;
        s.cloud_land_draws = shared_->land_draws;
        s.cloud_tile_draws = shared_->tile_draws;
        s.cloud_tile_rows = shared_->tile_rows;
        s.cloud_spans = shared_->spans_read;
        s.cloud_shadow_share = s.cloud_shadow != 0 ? shared_->shadow_share : 1.0f;
        s.cloud_shadow_bytes = shared_->shadow_bytes;
        s.sky_decks = shared_->decks;
        s.cloud_noise_ms = shared_->cloud_noise_ms;
        s.cloud_noise_cached = shared_->cloud_noise_cached;
        s.cloud_history_bytes = shared_->cloud_history_bytes;
        for (int i = 0; i < 3; ++i) {
            s.cloud_ambient_low[i] = shared_->ambient_low[i];
            s.cloud_ambient_top[i] = shared_->ambient_top[i];
            s.cloud_direct[i] = shared_->sun_irradiance[i];
        }
        s.cloud_drift[0] = shared_->drift[0] - shared_->flat_origin[0];
        s.cloud_drift[1] = shared_->drift[1] - shared_->flat_origin[1];
        s.cloud_cirrus_axis[0] = shared_->drift_dir[0];
        s.cloud_cirrus_axis[1] = shared_->drift_dir[1];
        s.cloud_cirrus_offset[0] = shared_->cirrus_offset[0];
        s.cloud_cirrus_offset[1] = shared_->cirrus_offset[1];
        s.cloud_cirrus_at_camera[0] = shared_->cirrus_at_camera[0];
        s.cloud_cirrus_at_camera[1] = shared_->cirrus_at_camera[1];
        s.cloud_noise_bytes = shared_->cloud_noise_bytes + (mean_ != 0 ? std::uint64_t{CloudNoise::kMeanSize} * CloudNoise::kMeanSize * 16u : 0u);
        s.cloud_map_bytes = (map_ != 0 ? std::uint64_t{WeatherMap::kSize} * WeatherMap::kSize * 4u : 0u) + (places_ != 0 ? std::uint64_t{WeatherMap::kSize} * WeatherMap::kSize * 4u : 0u) +
                            std::uint64_t{ground_size_[0]} * ground_size_[1] * 4u;
        return s;
    }
    [[nodiscard]] bool table(std::vector<float>& rgb, std::uint32_t& w, std::uint32_t& h, bool air) {
        if (stats_.gpu_tables && gpu_) {
            if (!gpu_->read(rgb, air)) return false;
        } else {
            if (table_.empty() || air) return false;
            rgb = table_;
        }
        w = AtmosphereTables::kViewW;
        h = AtmosphereTables::kViewH;
        return true;
    }
private:
    // the moon's disc terms at a phase angle: 1 / the lit share's mean over the disc, and the earthshine over the phase's moonlight
    void moon_terms(float phase_angle);
    float moon_phase_ = -1, moon_lit_ = 2, moon_earthshine_ = 0, moon_peak_ = 1.25f;
    // what each view's camera height turns into its discs, its fog layer and its night: the frame's bodies and air
    struct ViewTerms {
        std::shared_ptr<const AtmosphereTables> tables;
        Vec3 sun{0, 1, 0}, moon{0, -1, 0};
        double d_sun = 0, d_moon = 0, layer_height = 150, layer = 0;
        float sun_lux = 0, moon_lux = 0, display = 1, twinkle = 0, milky_way = 0;
        Sky moon_sky;                 // the Sky's disc fields (moon_disc_scale reads them)
        float moon_peak = 1.25f;      // moon_disc_peak of the phase
    };
    ViewTerms view_;
    // Keep each table's lighting in the units of its texels.
    struct TableLight {
        float ev100 = 15, horizon = 0;
        Vec3 reference{0, 1, 0}, zenith{};
        std::uint64_t bake_key = 0;
        float bake_altitude = -1;
        std::uint32_t arc = 0;
    };
    struct CpuKeys { std::uint64_t key = 0, bake_key = 0; float bake_altitude = -1, ev100 = 15; std::uint32_t arc = 0; };
    struct Table {
        std::uint64_t key = 0;
        float altitude = 2;
        TableLight light;
        std::vector<float> rgb, air;
        std::vector<float> ambient;  // the table the ground's light keeps while the sky shows a share of the moon's; empty without one
        bool ambient_leaves = false;  // `ambient` is the fade's target alone: the shown table is the ground's light again when it ends
    };
    // the bodies a CPU table is built about: the sun, after nautical dusk the moon when it stands elsewhere
    struct TableBodies { Vec3 first{0, 1, 0}, second{0, -1, 0}; float first_lux = 0, second_lux = 0; bool apart = false; SkyViewAmbient ambient; };
    [[nodiscard]] TableBodies table_bodies(const Sky& sky, Vec3 sun_q, Vec3 moon_q) const;
    [[nodiscard]] static Table make_table(const SkyView& view, const CpuKeys& keys, Vec3 reference);
    void show(const Table& t, bool fade);
    void fade_table();               // one step of the shown table towards fade_to_
    void upload_table();
    void keep(Table t);
    [[nodiscard]] bool land(std::uint64_t wanted, bool wait);  // false: not finished and not waited for, the build stays
    rn::Renderer& renderer_;
    std::unique_ptr<rn::GpuSkyTables> gpu_;  // made by the first frame that may use it
    std::uint64_t gpu_key_ = 0;
    rn::GpuSkyTables::Request gpu_request_;  // the last GPU build's inputs
    std::shared_ptr<Shared> shared_;
    std::shared_ptr<detail::MistFrame> mist_;
    void air_sources(ecs::World& world, std::vector<rn::AirSource>& out) const override;
    void present_mist(const Weather& set, const ResolvedWeather& weather, double seconds, std::uint32_t hz, bool high);  // what the mist draws from this frame
    // the wind the mist drifted by last, and the way it is ahead of its path: a wind set anew carries the banks on from where they stand
    std::optional<Weather> mist_wind_;
    double mist_ahead_[2] = {0, 0}, mist_seconds_ = 0;
    // the air on screen with the stepped weather it was asked for, and, while a changed one builds, the one it waits for
    struct ShownAir { std::shared_ptr<const AtmosphereTables> tables; ResolvedWeather weather; };
    struct AskedAir { Atmosphere air; ResolvedWeather weather; std::uint32_t change = 0; };
    struct AirDue { std::uint64_t key = 0, frame = 0; };
    ShownAir air_;
    std::optional<AskedAir> air_asked_;
    std::deque<AirDue> air_due_;     // a fixed-rate run's asked airs with the frame each counts as built in
    std::uint64_t air_frame_ = 0, air_key_ = 0, air_world_ = 0;
    std::uint32_t air_change_ = 0, air_shown_ = 0;  // the wanted air's changes so far, and the one on screen
    const ShownAir& frame_air(const Atmosphere& wanted, const ResolvedWeather& stepped, const rn::RenderSettings& settings);
    [[nodiscard]] std::shared_ptr<const AtmosphereTables> built_air(const Atmosphere& a, bool fixed) const;
    void ask_air(const Atmosphere& a, bool fixed);
    void drop_air() { air_ = {}; air_asked_.reset(); }
    // the table on the CPU: the quantized sun and altitude; with `spread` built on the job pool over kTableFrames frames, the last table shown till then
    void cpu_table(rn::Renderer& r, const Sky& sky, const std::shared_ptr<const AtmosphereTables>& tables, const CpuKeys& keys, Vec3 sun_q, Vec3 moon_q, float altitude,
                   const CloudShade& shade, float airglow, bool spread, bool fixed, bool valid_camera);
    // the frame's terms of the table: the body it is laid out about, the second body's light, from directions and an altitude
    // `apart`: the sky shows a share of the moon's light, and the ground's ambient light has a frame and illuminances of its own
    struct TableTerms { SkyViewFrame frame; float first = 0, second = 0; Vec3 reference{0, 1, 0}; bool apart = false; SkyViewFrame ambient_frame; SkyViewAmbient ambient; };
    TableTerms table_terms(const Sky& sky, const AtmosphereTables& tables, Vec3 sun, Vec3 moon, float altitude) const;
    // the renderer's features of this source: found by name each frame, made again when a renderer settings apply removed them
    struct Features { CloudFeature* clouds = nullptr; CloudShadowFeature* shadows = nullptr; RainFeature* rain = nullptr; detail::MistDraw* mist = nullptr; };
    Features features(rn::Renderer& r);
    std::uint64_t lut_ = 0;          // the runtime texture of the sky-view table
    std::uint64_t lut_air_ = 0;      // the air's table: its in-scatter per opacity, for the fog and the clouds
    std::uint64_t lut_ambient_ = 0;  // the table under the whole moon for the ambient probe, made when a Sky first shows a share of it
    std::uint64_t milky_way_ = 0;    // the Milky Way over the sky in the stars' frame, made again when the stars' axis turns
    std::uint64_t map_ = 0;          // the runtime texture of the clouds' weather map, and what it was built for
    std::uint64_t map_key_ = 0;
    std::uint64_t mean_ = 0;         // the runtime texture of the column means' table
    // the shown map's `clouds`, and the runtime textures of them and of the land's map, each with what it holds
    std::vector<std::uint8_t> map_places_;
    std::uint64_t places_ = 0, places_key_ = 0, ground_ = 0, ground_key_ = 0;
    std::array<std::uint32_t, 2> ground_size_{};
    // the map being built over frames (kMapRowsPerFrame rows a frame), its inputs and key; the shown map stays until it is done
    WeatherMap map_pending_;
    WindWay drift_shift_;                  // m a preview's clouds stand off the way from step 0, taken up where its wind was written over
    Weather drift_weather_;                // the last frame's
    std::uint64_t drift_world_ = 0;
    double drift_seconds_ = 0;
    // the land's map for a wind (manual 38), built on a job behind the shown one
    struct LandBuild { CloudGroundMap map; jobs::Counter done; };
    std::shared_ptr<LandBuild> land_build_;
    void update_land(const ecs::World& world, const ResolvedWeather& w, bool whole);
    // what the ground's showers left stays where it is once they end: the drift of their last frame
    void blow_on(const ecs::World& world, const Weather* we, ecs::Entity entity, const rn::RenderSettings& settings, double seconds);
    void show_showers(rn::Renderer& r, const Wetness* wet, float sun, const schema::Vec3d& eye, bool drawn);
    void map_showers(rn::Renderer& r, float unmarched);
    std::uint32_t drift_resets_ = 0, deck_resets_ = 0;
    std::uint64_t deck_seen_ = 0;    // what the sky deck's key holds beside its spot
    std::uint64_t sky_shape_key_ = 0;  // the sky's shape without its light: what a new bake is asked by
    Vec3 previous_sun_{}, bake_sun_{}, bake_moon_{};
    std::uint32_t sun_interval_ = 0, sky_interval_ = 0;
    std::uint32_t sun_arc_ = 0;
    std::uint64_t sun_sample_ = 0;
    bool drift_started_ = false;
    bool drift_anew_ = false;              // it was taken up anew since the last drawn sky
    double cirrus_axis_[2] = {1, 0}, cirrus_offset_[2] = {0, 0};  // the axis the cirrus' frame last had, its offset
    std::int64_t shown_origin_[2] = {0, 0};  // the shown map's first texel
    WeatherMapInputs map_pending_in_;
    std::uint64_t map_pending_key_ = 0;
    std::uint32_t map_resets_ = 0;
    bool map_for_layer_ = false;  // the layer keeps drawing until the march has its own map
    std::uint32_t map_pending_row_ = WeatherMap::kSize;
    double map_pending_ms_ = 0, map_pending_worst_ms_ = 0;
    bool map_pending_cut_ = false;  // the map in flight follows a teleport: the history starts again with it
    std::shared_ptr<MapJob> map_job_;  // live play's whole map on its way (manual 38, "The cloud model")
    void show_pending_map(rn::Renderer& r);
    std::uint64_t relief_ = 0;  // the low tier's cloud relief (manual 38, "The layer tier"), 0 until its texels are there
    std::shared_ptr<ReliefJob> relief_job_;
    void update_relief(rn::Renderer& r, bool live);
    void update_cloud_map(rn::Renderer& r, WeatherMapInputs in, double x, double z, bool live, bool for_layer);
    [[nodiscard]] bool map_jumped(double x, double z) const;
    // Adjacent elevations in the plan always have opposite parity.
    float mean_sunlight(const ResolvedWeather& w, Vec3 sun, bool volumetric, bool live) {
        if (w.cloud_form != CloudForm::Field && (mean_plan_.rgba.empty() || mean_plan_seed_ != w.seed) && !take_mean_plan(w.seed, live)) {
            unsettled_ = stats_.shaft_sunlight_pending = true;
            return mean_shown_;
        }
        const std::array<float, 13> key{w.cloud_coverage, w.cloud_density, w.cloud_altitude, w.cloud_thickness, w.cloud_type, static_cast<float>(w.seed), volumetric ? 1.0f : 0.0f, static_cast<float>(w.cloud_form),
                                        w.second_coverage, w.second_density, w.second_altitude, w.second_thickness, w.second_type};
        const float y = sun.y * 256.0f;
        if (key != mean_light_key_ || mean_cut_ != sky_cuts_ || (mean_rows_[0] == -1 && mean_rows_[1] == -1)) {
            mean_rows_[0] = mean_rows_[1] = -1;
            mean_light_key_ = key;
            mean_cut_ = sky_cuts_;
            mean_first_ = y;
        }
        const auto sample = [&](int row) {
            const int slot = row & 1;
            if (mean_rows_[slot] != row) {
                mean_values_[slot] = mean_sun_transmittance(w, static_cast<float>(row) / 256.0f, volumetric, mean_plan_);
                mean_rows_[slot] = row;
            }
            return mean_values_[slot];
        };
        const float rest = std::max(0.0f, 1.0f - std::abs(y - mean_first_));
        const float at = std::clamp(y + (std::round(mean_first_) - mean_first_) * rest, 0.0f, 256.0f);
        const int low = static_cast<int>(at);
        const float t = at - static_cast<float>(low);
        mean_light_ = sample(low);
        if (t > 0) mean_light_ += (sample(low + 1) - mean_light_) * t;
        if (!live) mean_share_ = 1;
        if (mean_share_ >= 1) return mean_shown_ = mean_light_;
        // the plan's mean comes in over the last one by the wall clock, a tenth of the way in a frame at most
        const std::int64_t now = platform::monotonic_ns();
        mean_share_ = std::min(mean_share_ + std::min(static_cast<float>(static_cast<double>(now - mean_ns_) / kMeanFadeNs), 0.1f), 1.0f);
        mean_ns_ = now;
        unsettled_ = stats_.shaft_sunlight_pending = true;
        return mean_shown_ = mean_from_ + (mean_light_ - mean_from_) * mean_share_;
    }
    // the seed's plan: a picture makes it at once, live play takes it from a background job; false while that runs
    bool take_mean_plan(std::uint32_t seed, bool live) {
        if (live) {
            if (mean_job_ != nullptr && mean_job_->key != seed) MapJob::drop(mean_job_);
            if (mean_job_ == nullptr) mean_job_ = MapJob::start("weather.mean_sun_plan", seed, [seed] { return mean_sun_plan(seed); });
            if (!mean_job_->done.load(std::memory_order_acquire)) return false;
            mean_plan_ = std::move(mean_job_->map);
            mean_from_ = mean_shown_;
            mean_share_ = 0;
            mean_ns_ = platform::monotonic_ns();
        } else {
            const core::LoadWait load_wait("the plan of the clouds' mean sunlight");
            mean_plan_ = mean_sun_plan(seed);
        }
        MapJob::drop(mean_job_);
        mean_plan_seed_ = seed;
        return true;
    }
    std::array<float, 13> mean_light_key_{};
    int mean_rows_[2] = {-1, -1};
    float mean_values_[2]{}, mean_first_ = 0;
    std::uint32_t mean_cut_ = 0;
    WeatherMap mean_plan_;  // mean_sun_plan of the seed
    std::shared_ptr<MapJob> mean_job_;
    std::uint32_t mean_plan_seed_ = 0;
    float mean_light_ = 1, mean_shown_ = 1, mean_from_ = 1, mean_share_ = 1;  // the plan's, what the last frame took, what it came from, how far
    std::int64_t mean_ns_ = 0;
    void drop_clouds(rn::Renderer& r, const Features& fx, CloudTier tier = CloudTier::Off) {
        fx.clouds->drop(tier);
        drop_map(r);
        if (tier != CloudTier::Volumetric) drop_means(r);
        MapJob::drop(mean_job_);
    }
    void drop_map(rn::Renderer& r) {
        if (map_ != 0) (void)r.destroy_texture(map_);
        map_ = map_key_ = 0;
        map_for_layer_ = false;
        relief_job_.reset();  // the relief itself stays, the same tile under every sky
        MapJob::drop(map_job_);
        map_pending_row_ = WeatherMap::kSize;
        map_pending_ = WeatherMap{};
        shared_->cloud_map = 0;
        drop_places(r);
        drop_ground(r);
        map_places_ = {};
    }
    void drop_places(rn::Renderer& r) {
        if (places_ != 0) (void)r.destroy_texture(places_);
        places_ = places_key_ = shared_->cloud_places = 0;
    }
    void drop_ground(rn::Renderer& r) {
        if (ground_ != 0) (void)r.destroy_texture(ground_);
        ground_ = ground_key_ = shared_->cloud_ground = 0;
        ground_size_ = {};
    }
    void update_land_textures(rn::Renderer& r);
    void drop_means(rn::Renderer& r) {
        if (mean_ != 0) (void)r.destroy_texture(mean_);
        mean_ = 0;
        shared_->cloud_mean = 0;
        noise_hold_.reset();
        noise_load_.reset();
    }
    std::shared_ptr<const CloudNoise> noise_hold_;  // the process's noises while the volumetric clouds draw: one load for the table and the feature
    std::shared_ptr<CloudNoiseLoad> noise_load_;
    // live play: true once the noises and the pipelines stand, both made off the frame
    bool clouds_arrived(rn::Renderer& r, const Features& fx) {
        if (!shared_->cloud_field && noise_hold_ == nullptr) noise_hold_ = shared_noise(noise_load_);
        const bool noise = shared_->cloud_field || noise_hold_ != nullptr;
        return fx.clouds->can_draw(r, noise);
    }
    bool unsettled_ = false;  // the clouds are on their way or fade in
    // the volumetric clouds' share by the wall clock, whole where the layer stood for no more than a blink before them
    bool fade_waited_ = false;
    std::int64_t waited_from_ns_ = 0, fade_ns_ = 0;
    float fade_share_ = 0;
    float fade_in(bool waits, bool draws, bool whole) {
        const std::int64_t now = platform::monotonic_ns();
        if (waits) {
            if (!fade_waited_) waited_from_ns_ = now;
            fade_waited_ = true;
            fade_ns_ = 0;
            return 0;
        }
        if (!draws || whole || !fade_waited_ || (fade_ns_ == 0 && static_cast<double>(now - waited_from_ns_) < kCloudBlinkNs)) { fade_waited_ = false; return 1; }
        if (fade_ns_ == 0) { fade_ns_ = now; fade_share_ = 0; }
        // the frame that makes the clouds' pipelines takes as long as the fade: a frame moves it by a tenth at most
        fade_share_ += std::min(static_cast<float>(static_cast<double>(now - fade_ns_) / kCloudFadeNs), 0.1f);
        fade_ns_ = now;
        if (fade_share_ >= 1) { fade_waited_ = false; return 1; }
        return fade_share_;
    }
    Vec3 milky_way_axis_{0, 0, 0};
    std::uint64_t lut_key_ = 0;
    Vec3 region_eye_{};
    double region_seconds_ = -1;
    // the ground's lee and ridges round the camera and what they were made for
    struct GustGroundKey {
        std::uint64_t world = 0, version = 0;
        std::int64_t x = 0, z = 0;
        float direction = 0, shelter = 0;
        bool operator==(const GustGroundKey&) const = default;
    } gust_ground_key_;
    std::array<std::uint8_t, sizeof(rn::FrameOverride::GustGround::exposure)> gust_ground_{};
    void ground_gusts(ecs::World& world, const ResolvedWeather& now, Vec3 eye, rn::FrameOverride& o);
    float present_ev_ = 15;          // the presentation's EV100 (presentation_ev100)
    TableLight cpu_light_, gpu_light_;
    Vec3 cloud_zenith_{0, 0, 0};     // the sky's zenith at the clouds' base before the display scale, the clouds' sky light, and what it was made for
    std::uint64_t cloud_zenith_key_ = 0;
    std::uint32_t zenith_cut_ = 0;
    struct ZenithBody {
        Vec3 first{}, sample{};
        Vec3 direction(Vec3 current, Vec3 rounded, bool start) {
            if (start) { first = current; sample = rounded; }
            const float distance = std::hypot(current.x - first.x, current.y - first.y, current.z - first.z);
            if (distance == 0) return sample;
            const float remaining = 1.0f - distance / static_cast<float>(kQuantumDegrees * kPi / 180.0);
            if (remaining <= 0) return current;
            // Release the first still's rounding error over one angular interval.
            const float x = current.x + (sample.x - first.x) * remaining;
            const float y = current.y + (sample.y - first.y) * remaining;
            const float z = current.z + (sample.z - first.z) * remaining;
            const float size = std::hypot(x, y, z);
            return {x / size, y / size, z / size};
        }
    };
    ZenithBody zenith_sun_, zenith_moon_;
    float lut_altitude_ = 2;
    std::vector<float> table_, table_air_;  // the table in display units and its air, rgb
    std::vector<float> table_ambient_;      // the ambient light's table beside them, empty without one
    Table fade_to_;                  // the table the shown one turns into over fade_left_ frames
    std::uint32_t fade_left_ = 0;
    float climb_ = 0, last_y_ = 0;   // the camera's altitude change a frame, smoothed, 0 after a cut
    bool jumped_ = true;             // the camera cut or jumped, or a cover waits: no fade until its own table shows
    std::uint64_t last_viewer_ = 0;
    std::uint32_t last_epoch_ = 0;
    TableLight baked_;               // the light of the sky the bake was last asked for
    std::uint32_t sky_cuts_ = 0;     // FrameOverride::sky_cuts
    std::deque<Table> kept_;         // the newest first
    std::unique_ptr<SkyViewBuild> pending_;  // the table building on the job pool, its key, and the frame it shows in
    CpuKeys pending_keys_;
    std::uint64_t pending_due_ = 0, frame_ = 0;
    bool gpu_bake_ = false;  // keep the GPU bake until a CPU table replaces it
    float bake_altitude_ = -1;       // the altitude step of the bake shown (both paths write it), -1 before the first
    std::int64_t last_begin_ns_ = 0;
    double interval_ns_ = 0;          // the frames' running mean interval: a frame well over it is late
    Vec3 pending_reference_{0, 1, 0};
    bool pending_late_ = false;       // the pending build was not finished at its frame
    bool pending_interrupted_ = false;  // the GPU took over during this CPU build
    bool pending_valid_ = false;      // the pending build started in a frame with a camera
    bool settled_ = false;            // a table built for a camera has shown: no frame waits for the pool from then on
    RenderStats stats_;
};

std::uint64_t hash_floats(const float* v, std::size_t n, std::uint64_t seed) { return core::xxh64(v, n * sizeof(float), seed); }

// how far from the camera a zone can change the picture: the far plane, where the world's fog leaves a thousandth (at most 100 km),
// and the clouds' march when clouds draw, which the bake's sky sees on every side
double zone_reach(float far_plane, float fog, bool clouds) {
    const double haze = fog > 0 ? std::min(std::log(1000.0) / static_cast<double>(fog), 100000.0) : 100000.0;
    return std::max({static_cast<double>(far_plane), haze, clouds ? kCloudsFar : 0.0});
}

// once a world: more zones reach the view than the GPU's records hold
std::mutex g_zone_warn_mutex;
std::unordered_set<std::uint64_t> g_zone_warned;
void warn_zones(const ecs::World& world, std::size_t reached) {
    const std::lock_guard<std::mutex> lock(g_zone_warn_mutex);
    if (!g_zone_warned.insert(world.id()).second) return;
    core::emit(core::Severity::Warning, "weather", std::to_string(reached) + " weather zones reach the view and the GPU holds " + std::to_string(rn::kWeatherZones) +
               ": the nearest draw, the others' fog, clouds and rain are left out (manual 38, \"Weather zones\")");
}

// once a world: the sun is up and one of the world's own values takes its direct light away
std::mutex g_dark_sun_mutex;
std::unordered_set<std::uint64_t> g_dark_sun_told;
void tell_dark_sun(const ecs::World& world, std::string_view field) {
    const std::lock_guard<std::mutex> lock(g_dark_sun_mutex);
    if (!g_dark_sun_told.insert(world.id()).second) return;
    core::emit(core::Severity::Warning, "weather", std::string(field) + " is 0: surfaces get no direct sunlight and no shadow from the sun "
               "(a C# struct made with new holds 0 in every field left out; Add<T>(entity) brings the defaults)");
}

std::unordered_set<std::uint64_t> g_thin_warned;
void warn_thin_cover(const ecs::World& world, const ResolvedWeather& w) {
    const std::lock_guard<std::mutex> lock(g_zone_warn_mutex);
    if (!g_thin_warned.insert(world.id()).second) return;
    const auto percent = [](float v) { return std::to_string(core::saturate_cast<int>(std::round(100.0f * v))) + " percent"; };
    core::emit(core::Severity::Warning, "weather", "the weather asks for rain under a cover of " + percent(w.cloud_coverage) + ", which holds " +
               (w.cloud_coverage <= kRainThin[0] ? "no cloud large enough to rain, so it rains everywhere" : "too few clouds large enough to rain, so part of the rain falls everywhere") +
               ": showers need " + percent(kRainThin[1]) + " or more, or set rain_source to Everywhere (manual 38, \"Rain from the clouds\")");
}

// the unit vector of an azimuth and an elevation in degrees (+y up)
Vec3 direction_of(double azimuth, double elevation) {
    const double a = azimuth * kPi / 180.0, e = elevation * kPi / 180.0;
    return {static_cast<float>(dm::cos(e) * dm::cos(a)), static_cast<float>(dm::sin(e)), static_cast<float>(dm::cos(e) * dm::sin(a))};
}

void SkySource::moon_terms(float phase_angle) {
    if (phase_angle == moon_phase_) return;
    moon_phase_ = phase_angle;
    moon_lit_ = 1.0f / std::max(moon_lit_mean(phase_angle), 1e-6f);
    moon_earthshine_ = earthshine(phase_angle) / std::max(moon_brightness(phase_angle), 1e-9f);
    moon_peak_ = moon_disc_peak(phase_angle);
}

SkySource::TableTerms SkySource::table_terms(const Sky& sky, const AtmosphereTables& tables, Vec3 sun, Vec3 moon, float altitude) const {
    TableTerms t;
    const float share = moon_sky_share(sky);
    const float whole = moon_in_table(sky, sun, moon) ? sky.moon_illuminance * moon_brightness(moon_phase_angle(sun, moon)) : 0.0f;
    const float moon_lux = whole * share;
    // the table is symmetric about its reference body's vertical: the sun's, after nautical dusk the moon's when it stands elsewhere
    const bool moon_frame = !full_moon(sky) && sun.y < kMoonFrameBelow;
    t.frame = moon_frame ? sky_view_frame(tables, altitude, moon, sun, sky.sun_illuminance) : sky_view_frame(tables, altitude, sun, moon, moon_lux);
    t.first = moon_frame ? moon_lux : sky.sun_illuminance;
    t.second = moon_frame ? sky.sun_illuminance : moon_lux;
    t.reference = moon_frame ? moon : sun;
    // a moon deep under the horizon lights no sky worth a second table
    t.apart = share != 1.0f && whole > 0 && moon.y > kMoonSkyAbove;
    if (t.apart) {
        t.ambient_frame = moon_frame ? t.frame : sky_view_frame(tables, altitude, sun, moon, whole);
        t.ambient = moon_frame ? SkyViewAmbient{whole, sky.sun_illuminance} : SkyViewAmbient{sky.sun_illuminance, whole};
    }
    return t;
}

SkySource::TableBodies SkySource::table_bodies(const Sky& sky, Vec3 sun_q, Vec3 moon_q) const {
    const float share = moon_sky_share(sky);
    const float whole = moon_in_table(sky, sun_q, moon_q) ? sky.moon_illuminance * moon_brightness(moon_phase_angle(sun_q, moon_q)) : 0.0f;
    const float moon = whole * share;
    const bool apart = share != 1.0f && whole > 0 && moon_q.y > kMoonSkyAbove;
    if (!full_moon(sky) && sun_q.y < kMoonFrameBelow) return TableBodies{moon_q, sun_q, moon, sky.sun_illuminance, apart, SkyViewAmbient{whole, sky.sun_illuminance}};
    return TableBodies{sun_q, moon_q, sky.sun_illuminance, moon, apart, SkyViewAmbient{sky.sun_illuminance, whole}};
}

SkySource::Table SkySource::make_table(const SkyView& view, const CpuKeys& keys, Vec3 reference) {
    Table t;
    t.key = keys.key;
    t.altitude = view.altitude;
    const float k = static_cast<float>(kPi) * display_scale(keys.ev100);
    t.rgb.assign(view.luminance.size() * 3, 0.0f);
    t.air.assign(view.air.size() * 3, 0.0f);
    for (std::size_t i = 0; i < view.luminance.size(); ++i) {
        const Vec3 l = view.luminance[i];
        t.rgb[i * 3] = l.x * k; t.rgb[i * 3 + 1] = l.y * k; t.rgb[i * 3 + 2] = l.z * k;
    }
    for (std::size_t i = 0; i < view.air.size(); ++i) {
        const Vec3 a = view.air[i];
        t.air[i * 3] = a.x * k; t.air[i * 3 + 1] = a.y * k; t.air[i * 3 + 2] = a.z * k;
    }
    t.ambient.assign(view.ambient.size() * 3, 0.0f);
    for (std::size_t i = 0; i < view.ambient.size(); ++i) {
        const Vec3 a = view.ambient[i];
        t.ambient[i * 3] = a.x * k; t.ambient[i * 3 + 1] = a.y * k; t.ambient[i * 3 + 2] = a.z * k;
    }
    t.light = {keys.ev100, view.horizon, reference, {t.rgb[0], t.rgb[1], t.rgb[2]}, keys.bake_key, keys.bake_altitude, keys.arc};
    return t;
}

// a table of the same body fades in, its bake waits for the last step; any other stands at once
void SkySource::show(const Table& t, bool fade) {
    const float step = std::fabs(t.altitude - lut_altitude_);
    lut_key_ = t.key;
    lut_altitude_ = t.altitude;
    const Vec3 a = cpu_light_.reference, b = t.light.reference;
    const float stops = cpu_light_.ev100 - t.light.ev100;
    // Two tables of one sweep can stand many frames apart. A change to the opposite body still cuts.
    const float dot = a.x * b.x + a.y * b.y + a.z * b.z;
    const bool follows = cpu_light_.arc == t.light.arc && (dot > 0.999f || (sun_sample_ != 0 && dot > 0));
    fade = fade && follows && !jumped_ && !gpu_bake_ && std::fabs(stops) <= kHistoryStops && t.rgb.size() == table_.size() && t.air.size() == table_air_.size();
    gpu_bake_ = false;
    if (fade) {
        // a table that comes before the last one has faded in leaves that one's bake due
        if (fade_left_ > 0) { cpu_light_.bake_key = fade_to_.light.bake_key; cpu_light_.bake_altitude = fade_to_.light.bake_altitude; }
        // an ambient table that comes or goes fades too: before and after it the shown table is the ground's light
        const bool comes = !t.ambient.empty() && table_ambient_.empty(), leaves = t.ambient.empty() && !table_ambient_.empty();
        if (comes) table_ambient_ = table_;
        // the rows are display units: those shown go to the new table's exposure and keep their light
        if (stops != 0.0f) {
            const float k = std::exp2(stops);
            for (float& v : table_) v *= k;
            for (float& v : table_air_) v *= k;
            for (float& v : table_ambient_) v *= k;
            cpu_light_.zenith = {table_[0], table_[1], table_[2]};
            cpu_light_.ev100 = t.light.ev100;
            upload_table();
        } else if (comes) {
            upload_table();
        }
        fade_to_ = t;
        fade_to_.ambient_leaves = leaves;
        if (leaves) fade_to_.ambient = fade_to_.rgb;
        const float climb = climb_ > 0 ? std::min(kClimbShare * step / climb_, kClimbFade) : 0.0f;
        fade_left_ = std::max({fade_left_, kTableFade, jage::core::saturate_cast<std::uint32_t>(climb)});
        return;
    }
    fade_left_ = 0;
    table_ = t.rgb;
    table_air_ = t.air;
    if (t.ambient_leaves) table_ambient_.clear();
    else table_ambient_ = t.ambient;
    cpu_light_ = t.light;
    upload_table();
}

void SkySource::fade_table() {
    const std::int64_t t0 = platform::monotonic_ns();
    const float k = 1.0f / static_cast<float>(fade_left_--);
    if (fade_left_ == 0) {
        table_ = fade_to_.rgb;
        table_air_ = fade_to_.air;
        if (fade_to_.ambient_leaves) table_ambient_.clear();
        else table_ambient_ = fade_to_.ambient;
        cpu_light_ = fade_to_.light;
    } else {
        for (std::size_t i = 0; i < table_.size(); ++i) table_[i] += (fade_to_.rgb[i] - table_[i]) * k;
        for (std::size_t i = 0; i < table_air_.size(); ++i) table_air_[i] += (fade_to_.air[i] - table_air_[i]) * k;
        for (std::size_t i = 0; i < table_ambient_.size(); ++i) table_ambient_[i] += (fade_to_.ambient[i] - table_ambient_[i]) * k;
        TableLight& l = cpu_light_;
        const TableLight& to = fade_to_.light;
        l.horizon += (to.horizon - l.horizon) * k;
        l.zenith = {table_[0], table_[1], table_[2]};
        const Vec3 r{l.reference.x + (to.reference.x - l.reference.x) * k, l.reference.y + (to.reference.y - l.reference.y) * k, l.reference.z + (to.reference.z - l.reference.z) * k};
        const float n = 1.0f / std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z);
        l.reference = {r.x * n, r.y * n, r.z * n};
    }
    upload_table();
    stats_.table_fade_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
}

void SkySource::upload_table() {
    std::vector<schema::Color> pixels(table_.size() / 3);
    if (!table_ambient_.empty() && lut_ambient_ == 0) {
        lut_ambient_ = renderer_.create_texture("weather-sky-view-ambient", AtmosphereTables::kViewW, AtmosphereTables::kViewH, rn::TextureFormat::RGBAFloat, true, false);
        if (rn::RuntimeTexture* t = renderer_.runtime_texture(lut_ambient_)) {
            t->sampler.filter = assets::TextureFilter::Bilinear;
            t->sampler.wrap_u = t->sampler.wrap_v = assets::TextureWrap::Clamp;
        }
    }
    for (const auto& [id, rgb] : {std::pair{lut_, &table_}, std::pair{lut_air_, &table_air_}, std::pair{lut_ambient_, &table_ambient_}}) {
        if (id == 0) continue;
        if (rgb->size() != pixels.size() * 3) continue;
        for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = schema::Color{(*rgb)[i * 3], (*rgb)[i * 3 + 1], (*rgb)[i * 3 + 2], 1.0f};
        if (rn::RuntimeTexture* rt = renderer_.runtime_texture(id)) {
            (void)rt->set_pixels(pixels);
            (void)renderer_.apply_texture(id);
        }
    }
}

void SkySource::keep(Table t) {
    std::erase_if(kept_, [&](const Table& k) { return k.key == t.key; });
    kept_.push_front(std::move(t));
    while (kept_.size() > kKeptTables) kept_.pop_back();
}

// the table on the job pool shows once every row is in it; frames that do not follow each other finish it here
bool SkySource::land(std::uint64_t wanted, bool wait) {
    submit_sky_view(*pending_, AtmosphereTables::kViewH);
    if (!pending_->ready()) {
        if (!wait) return false;
        const std::int64_t t0 = platform::monotonic_ns();
        jobs::wait(pending_->done);
        stats_.table_wait_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        stats_.table_wait_worst_ms = std::max(stats_.table_wait_worst_ms, stats_.table_wait_ms);
        ++stats_.table_blocking;
    }
    Table t = make_table(pending_->view, pending_keys_, pending_reference_);
    pending_.reset();
    if (lut_key_ != wanted && ((!pending_interrupted_ && t.light.arc == sun_arc_) || t.key == wanted)) show(t, settled_);
    keep(std::move(t));
    return true;
}

void SkySource::update_land(const ecs::World& world, const ResolvedWeather& w, bool whole) {
    Shared& sh = *shared_;
    bool wanted = w.cloud_terrain > 0 || w.cloud_altitude_above == CloudHeight::Ground;
    for (const ResolvedZone& z : sh.all_zones) wanted = wanted || z.weather.cloud_terrain > 0;
    const std::shared_ptr<const CloudGround> land = wanted ? cloud_ground(world) : nullptr;
    // a flat country leaves the clouds as they are
    if (land == nullptr || (land->most_relief <= CloudGround::kReliefFrom && w.cloud_altitude_above != CloudHeight::Ground)) { sh.ground.reset(); land_build_.reset(); return; }
    const std::array<std::int32_t, 2> wind = cloud_ground_wind(w.wind_speed, w.wind_direction);
    const auto fits = [&](const CloudGroundMap* m) { return m != nullptr && m->ground == land && m->turn == wind[0] && m->pace == wind[1]; };
    if (land_build_ != nullptr && land_build_->done.done()) {
        const std::shared_ptr<LandBuild> made = std::exchange(land_build_, nullptr);
        sh.ground = std::shared_ptr<const CloudGroundMap>(made, &made->map);
    }
    if (fits(sh.ground.get())) return;
    whole = whole || !jobs::started() || jobs::worker_count() <= 1;
    if (land_build_ != nullptr && !whole) return;
    const auto build = std::make_shared<LandBuild>();
    const auto make = [land, wind](CloudGroundMap& map) { map = start_cloud_ground_map(land, wind[0], wind[1]); fill_cloud_ground_map(map); };
    if (whole) {
        land_build_.reset();
        const core::LoadWait load_wait("the land under the clouds");
        make(build->map);
        sh.ground = std::shared_ptr<const CloudGroundMap>(build, &build->map);
        return;
    }
    land_build_ = build;
    jobs::run(jobs::JobDesc{.name = "weather.clouds_land", .subsystem = "weather", .fn = [build, make] { make(build->map); }, .signal = &build->done, .background = true});
}

namespace {
std::vector<rn::Color32> colours_of(std::span<const std::uint8_t> rgba) {
    std::vector<rn::Color32> pixels(rgba.size() / 4);
    for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = rn::Color32{rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2], rgba[i * 4 + 3]};
    return pixels;
}
}  // namespace

// what the clouds read beside the weather map over land or with a spread: the land's map, and in the volumetric tier each cloud's place
void SkySource::update_land_textures(rn::Renderer& r) {
    Shared& sh = *shared_;
    const auto show = [&](std::uint64_t id, std::span<const std::uint8_t> rgba) {
        if (rn::RuntimeTexture* t = r.runtime_texture(id)) {
            (void)t->set_pixels32(colours_of(rgba));
            (void)r.apply_texture(id);
        }
    };
    if (sh.ground == nullptr) {
        drop_ground(r);
    } else if (ground_key_ != sh.ground->hash) {
        const std::array<std::uint32_t, 2> size{sh.ground->width * 2, sh.ground->depth};
        if (ground_ != 0 && ground_size_ != size) drop_ground(r);
        if (ground_ == 0) ground_ = r.create_texture("weather-cloud-ground", size[0], size[1], rn::TextureFormat::RGBA8, true, false);
        ground_size_ = size;
        ground_key_ = sh.ground->hash;
        show(ground_, sh.ground->rgba);
    }
    sh.cloud_ground = ground_;
    if (!sh.on_land || sh.layer || map_places_.empty()) {
        drop_places(r);
        return;
    }
    if (places_key_ != map_key_) {
        if (places_ == 0) places_ = r.create_texture("weather-cloud-places", WeatherMap::kSize, WeatherMap::kSize, rn::TextureFormat::RGBA8, true, false);
        places_key_ = map_key_;
        show(places_, map_places_);
    }
    sh.cloud_places = places_;
}

// the weather map around the drifted camera: rebuilt on a staircase step of the type, a new seed, or a move of the window
bool SkySource::map_jumped(double x, double z) const {
    const std::array<std::int64_t, 2> corner = weather_map_origin(x, z);
    const std::int64_t step = WeatherMap::kSize / 8;
    return map_key_ != 0 && (std::llabs(corner[0] - shown_origin_[0]) > step || std::llabs(corner[1] - shown_origin_[1]) > step);
}

// the relief's texels, in live play from a background job; until they are there the layer is in the sky's map
void SkySource::update_relief(rn::Renderer& r, bool live) {
    if (relief_ != 0) return;
    std::vector<std::uint8_t> rgba;
    if (live) {
        if (relief_job_ == nullptr) relief_job_ = ReliefJob::start();
        if (!relief_job_->done.load(std::memory_order_acquire)) return;
        rgba = std::move(relief_job_->rgba);
        relief_job_.reset();
    } else {
        const core::LoadWait load_wait("the relief of the low tier's clouds");
        rgba = layer_relief();
    }
    relief_ = r.create_texture("weather-layer-relief", kLayerReliefSize, kLayerReliefSize, rn::TextureFormat::RGBA8, true, true);
    rn::RuntimeTexture* t = r.runtime_texture(relief_);
    if (t == nullptr) return;
    t->sampler.filter = assets::TextureFilter::Trilinear;
    std::vector<rn::Color32> pixels(rgba.size() / 4);
    for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = rn::Color32{rgba[i * 4], rgba[i * 4 + 1], rgba[i * 4 + 2], rgba[i * 4 + 3]};
    (void)t->set_pixels32(pixels);
    (void)r.apply_texture(relief_);
}

// the finished map in flight becomes the shown one
void SkySource::show_pending_map(rn::Renderer& r) {
    Shared& sh = *shared_;
    map_places_ = std::move(map_pending_.clouds);
    if (rn::RuntimeTexture* t = r.runtime_texture(map_)) {
        (void)t->set_pixels32(colours_of(map_pending_.rgba));
        (void)r.apply_texture(map_);
    }
    sh.map_corner[0] = static_cast<double>(map_pending_.origin[0]) * WeatherMap::kTexel;
    sh.map_corner[1] = static_cast<double>(map_pending_.origin[1]) * WeatherMap::kTexel;
    sh.map_types[0] = map_pending_.type_min;
    sh.map_types[1] = map_pending_.type_max;
    sh.map_type = map_pending_.type;
    stats_.cloud_map_hash = map_pending_.hash;
    ++stats_.cloud_map_builds;
    map_key_ = sh.cloud_map_key = map_pending_key_;
    sh.cloud_map = map_;
    if (map_pending_cut_) {
        ++sh.cloud_resets;
        map_resets_ = sh.cloud_resets;
    }
    shown_origin_[0] = map_pending_.origin[0];
    shown_origin_[1] = map_pending_.origin[1];
}

void SkySource::update_cloud_map(rn::Renderer& r, WeatherMapInputs in, double x, double z, bool live, bool for_layer) {
    const std::array<std::int64_t, 2> corner = weather_map_origin(x, z);
    const double key_in[] = {static_cast<double>(in.seed), static_cast<double>(in.cloud_type), static_cast<double>(corner[0]), static_cast<double>(corner[1])};
    const std::uint64_t key = core::xxh64(key_in, sizeof key_in, 0xC10D);
    Shared& sh = *shared_;
    if (map_ == 0) {
        map_ = r.create_texture("weather-cloud-map", WeatherMap::kSize, WeatherMap::kSize, rn::TextureFormat::RGBA8, true, false);
        map_key_ = 0;
        map_pending_row_ = WeatherMap::kSize;
    }
    if (map_ == 0) { sh.cloud_map = 0; return; }
    const bool after_layer = map_for_layer_ && !for_layer;
    const bool reset = sh.cloud_resets != map_resets_ || after_layer;
    map_resets_ = sh.cloud_resets;
    // a camera that jumped more than a window step from the shown map's (a teleport) takes a new map and restarts the history with it
    const bool jump = map_jumped(x, z);
    // Keep the layer's map visible while the worker builds the first one for the march.
    sh.cloud_map = map_key_ != 0 && !(live && jump) ? map_ : 0;
    if (live && (sh.cloud_map == 0 || (after_layer && key != map_key_))) {
        // one background job builds it whole; a job for another place or other settings is dropped
        map_pending_row_ = WeatherMap::kSize;
        if (map_job_ != nullptr && map_job_->key != key) MapJob::drop(map_job_);
        if (map_job_ == nullptr) { map_job_ = MapJob::start("weather.cloud_map_build", key, [in, x, z] { return build_weather_map(in, x, z); }); return; }
        if (!map_job_->done.load(std::memory_order_acquire)) return;
        const std::int64_t taken = platform::monotonic_ns();
        map_pending_ = std::move(map_job_->map);
        map_pending_key_ = key;
        map_pending_cut_ = jump && !reset;
        stats_.cloud_map_ms = map_job_->ms;
        map_job_.reset();
        show_pending_map(r);
        map_for_layer_ = for_layer;
        stats_.cloud_map_frame_ms = static_cast<double>(platform::monotonic_ns() - taken) / 1e6;
        stats_.cloud_map_frames = 0;
        return;
    }
    MapJob::drop(map_job_);
    map_for_layer_ = for_layer;
    if (key == map_key_) {
        map_pending_row_ = WeatherMap::kSize;
        return;
    }
    const std::int64_t t0 = platform::monotonic_ns();
    // Finish the rows across short weather steps, except on a reset or a teleport.
    if (map_pending_row_ == WeatherMap::kSize || (key != map_pending_key_ && (reset || jump))) {
        map_pending_ = start_weather_map(in, x, z);
        map_pending_in_ = in;
        map_pending_key_ = key;
        map_pending_row_ = 0;
        map_pending_ms_ = map_pending_worst_ms_ = 0;
        map_pending_cut_ = false;
    }
    map_pending_cut_ = map_pending_cut_ || (jump && !reset);
    const std::uint32_t rows = !live && (map_key_ == 0 || reset || jump) ? WeatherMap::kSize : kMapRowsPerFrame;
    std::optional<core::LoadWait> load_wait;
    if (rows == WeatherMap::kSize) load_wait.emplace("a whole weather map of the clouds");
    build_weather_map_rows(map_pending_in_, map_pending_, map_pending_row_, rows);
    load_wait.reset();
    map_pending_row_ = std::min(map_pending_row_ + rows, WeatherMap::kSize);
    if (map_pending_row_ == WeatherMap::kSize) {
        finish_weather_map(map_pending_);
        show_pending_map(r);
    }
    const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    map_pending_ms_ += ms;
    map_pending_worst_ms_ = std::max(map_pending_worst_ms_, ms);
    if (map_pending_row_ == WeatherMap::kSize) {
        stats_.cloud_map_ms = map_pending_ms_;
        stats_.cloud_map_frame_ms = map_pending_worst_ms_;
        stats_.cloud_map_frames = (WeatherMap::kSize + rows - 1) / rows;
    }
}

SkySource::Features SkySource::features(rn::Renderer& r) {
    Features found;
    for (const std::unique_ptr<rn::RendererFeature>& f : r.features()) {
        if (f->name() == "Weather Clouds") found.clouds = static_cast<CloudFeature*>(f.get());
        else if (f->name() == "Weather Cloud Shadows") found.shadows = static_cast<CloudShadowFeature*>(f.get());
        else if (f->name() == "Weather Rain") found.rain = static_cast<RainFeature*>(f.get());
        else if (f->name() == detail::kMistFeatureName) found.mist = static_cast<detail::MistDraw*>(f.get());
    }
    if (found.clouds == nullptr) {
        auto clouds = std::make_unique<CloudFeature>(shared_);
        found.clouds = clouds.get();
        r.add_feature(std::move(clouds));
    }
    if (found.shadows == nullptr) {
        auto shadows = std::make_unique<CloudShadowFeature>(found.clouds);
        found.shadows = shadows.get();
        r.add_feature(std::move(shadows));
    }
    found.shadows->follow(found.clouds);
    if (found.rain == nullptr) {
        auto rain = std::make_unique<RainFeature>(shared_);
        found.rain = rain.get();
        r.add_feature(std::move(rain));
    }
    // over the clouds, which stand behind it
    if (found.mist == nullptr) {
        auto mist = detail::make_mist_feature(mist_);
        found.mist = mist.get();
        r.add_feature(std::move(mist));
    }
    return found;
}

void SkySource::cpu_table(rn::Renderer& r, const Sky& sky, const std::shared_ptr<const AtmosphereTables>& tables, const CpuKeys& keys, Vec3 sun_q, Vec3 moon_q, float altitude,
                          const CloudShade& shade, float airglow, bool spread, bool fixed, bool valid_camera) {
    if (lut_ == 0 || lut_air_ == 0) {
        for (std::uint64_t* id : {&lut_, &lut_air_}) {
            if (*id != 0) continue;
            *id = r.create_texture(id == &lut_ ? "weather-sky-view" : "weather-sky-view-air", AtmosphereTables::kViewW, AtmosphereTables::kViewH, rn::TextureFormat::RGBAFloat, true, false);
            if (rn::RuntimeTexture* t = r.runtime_texture(*id)) {
                t->sampler.filter = assets::TextureFilter::Bilinear;
                t->sampler.wrap_u = t->sampler.wrap_v = assets::TextureWrap::Clamp;
            }
        }
        lut_key_ = 0;
    }
    if (lut_ == 0 || lut_air_ == 0) return;
    const std::uint64_t key = keys.key;
    // a build's rows go to the pool spread over its frames; a late frame hands over none, the next ones catch up
    const std::int64_t now = platform::monotonic_ns();
    const double interval = last_begin_ns_ != 0 ? static_cast<double>(now - last_begin_ns_) : 0.0;
    last_begin_ns_ = now;
    const bool late = interval_ns_ > 0 && interval > 1.5 * interval_ns_;
    if (interval > 0) interval_ns_ = interval_ns_ > 0 ? interval_ns_ * 0.9 + interval * 0.1 : interval;
    // every row is with the pool kTableSlack frames before the table lands, so its last jobs finish beside the frames' own
    const auto rows_now = [&]() -> std::uint32_t {
        const std::uint64_t by = pending_due_ - kTableSlack;
        const auto frames = static_cast<std::uint32_t>(by > frame_ ? by - frame_ : 1);
        if (late && frames > 1) { ++stats_.table_yields; return 0; }
        const std::uint32_t left = AtmosphereTables::kViewH - pending_->rows_submitted;
        return (left + frames - 1) / frames;
    };
    // the due frame finishes a build until a real camera's table has shown, in a fixed-rate run, and with one worker, who alone would take its rows
    if (pending_ && (!spread || frame_ >= pending_due_)) {
        const bool wait = !spread || !settled_ || fixed || jobs::worker_count() <= 1;
        if (land(key, wait)) {
            settled_ = settled_ || pending_valid_;
        } else {
            if (!pending_late_) ++stats_.table_late;
            pending_late_ = true;
            stats_.table_late_frames = std::max(stats_.table_late_frames, static_cast<std::uint32_t>(frame_ - pending_due_ + 1));
        }
    } else if (pending_) submit_sky_view(*pending_, rows_now());
    if (key != lut_key_ || table_.empty()) {
        const TableBodies b = table_bodies(sky, sun_q, moon_q);
        const auto hit = std::find_if(kept_.begin(), kept_.end(), [&](const Table& t) { return t.key == key; });
        if (hit != kept_.end()) {
            Table t = *hit;
            t.light.arc = keys.arc;
            show(t, spread && settled_);
            keep(std::move(t));
            ++stats_.table_hits;
        } else if (!spread) {
            const std::int64_t t0 = platform::monotonic_ns();
            Table t;
            {
                JAGE_PROFILE_ZONE("weather.render.sky_view", "weather");
                t = make_table(build_sky_view(*tables, altitude, b.first, b.first_lux, b.second, b.second_lux, shade, airglow, b.apart ? &b.ambient : nullptr), keys, b.first);
            }
            show(t, false);
            keep(std::move(t));
            stats_.table_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
            stats_.table_wait_worst_ms = std::max(stats_.table_wait_worst_ms, stats_.table_ms);
            ++stats_.table_builds;
            ++stats_.table_blocking;
        } else if (!pending_) {
            pending_ = start_sky_view(tables, altitude, b.first, b.first_lux, b.second, b.second_lux, shade, airglow, b.apart ? &b.ambient : nullptr);
            pending_keys_ = keys;
            pending_reference_ = b.first;
            pending_due_ = frame_ + kTableFrames;
            pending_late_ = false;
            pending_interrupted_ = false;
            pending_valid_ = valid_camera;
            submit_sky_view(*pending_, rows_now());
            ++stats_.table_builds;
        }
    }
    settled_ = settled_ || (valid_camera && key == lut_key_);
    // a frame that does not follow the one before shows its own table whole
    if (fade_left_ > 0 && (!spread || jumped_)) show(Table{fade_to_}, false);
    else if (fade_left_ > 0) fade_table();
}

// the tables of an air once it is built; a fixed-rate run counts it built at its due frame, neither before nor after
std::shared_ptr<const AtmosphereTables> SkySource::built_air(const Atmosphere& a, bool fixed) const {
    if (!fixed) return ready_tables(a);
    const std::uint64_t key = atmosphere_cache_key(a);
    const auto due = std::find_if(air_due_.begin(), air_due_.end(), [&](const AirDue& d) { return d.key == key; });
    return due != air_due_.end() && air_frame_ >= due->frame ? cached_tables(a) : nullptr;
}

void SkySource::ask_air(const Atmosphere& a, bool fixed) {
    if (fixed) {
        const std::uint64_t key = atmosphere_cache_key(a);
        if (std::none_of(air_due_.begin(), air_due_.end(), [&](const AirDue& d) { return d.key == key; })) {
            air_due_.push_back({key, air_frame_ + kAirFrames});
            if (air_due_.size() > kKeptAirs) air_due_.pop_front();
        }
    }
    prefetch_tables(a);
}

// Frames that follow each other keep the last air while the changed one builds; a still, the first frame and a program without workers wait.
const SkySource::ShownAir& SkySource::frame_air(const Atmosphere& wanted, const ResolvedWeather& stepped, const rn::RenderSettings& settings) {
    ++air_frame_;
    const std::uint64_t key = atmosphere_cache_key(wanted);
    if (key != air_key_) { air_key_ = key; ++air_change_; }
    const bool fixed = settings.fixed_frames, follows = settings.environment_amortised && air_.tables && (fixed || jobs::started());
    std::shared_ptr<const AtmosphereTables> now = air_.tables && atmosphere_cache_key(air_.tables->atmosphere) == key ? air_.tables :
                                                  follows ? built_air(wanted, fixed) : cached_tables(wanted);
    if (now) {
        air_ = {std::move(now), stepped};
        air_shown_ = air_change_;
        air_asked_.reset();
        return air_;
    }
    // one build at a time, then the newest: an air that changes every frame is never ready itself
    if (air_asked_) if (auto done = built_air(air_asked_->air, fixed)) {
        air_ = {std::move(done), air_asked_->weather};
        air_shown_ = air_asked_->change;
        air_asked_.reset();
    }
    if (!air_asked_) air_asked_ = AskedAir{wanted, stepped, air_change_};
    ask_air(air_asked_->air, fixed);
    return air_;
}

// the Snow as the renderer's surfaces read it
rn::FrameOverride::LyingSnow lying_snow(const Snow* s) {
    rn::FrameOverride::LyingSnow o;
    if (s == nullptr || !(s->amount > 0.0f) || !std::isfinite(s->height)) return o;
    const auto cosine = [](float degrees) { return static_cast<float>(dm::cos(static_cast<double>(degrees) * 3.14159265358979323846 / 180.0)); };
    const float slope = std::isfinite(s->slope) ? std::clamp(s->slope, 10.0f, 90.0f) : Snow{}.slope;
    const Vec3 towards = wind_vector(1.0f, std::isfinite(s->wind_direction) ? s->wind_direction : 0.0f);
    o.amount = std::min(s->amount, 1.0f);
    o.height = s->height;
    o.band = std::isfinite(s->height_band) ? std::max(s->height_band, 0.0f) : 0.0f;
    o.steepest = cosine(slope);
    o.whole = cosine(slope - 10.0f);
    o.towards[0] = towards.x;
    o.towards[1] = towards.z;
    return o;
}

// The wetness as the renderer's surfaces read it: the world's outside the zones, a zone's own where its entity carries one
rn::FrameOverride::Wet wet_surfaces(const Wetness* w, bool fine) {
    rn::FrameOverride::Wet o;
    o.fine = fine;
    if (w == nullptr) return o;
    o.film = std::clamp(w->level, 0.0f, 1.0f);
    o.share = std::clamp(w->water, 0.0f, 1.0f) * std::clamp(w->puddles, 0.0f, 1.0f);
    return o;
}
void wet_zones(ecs::World& world, std::span<const ResolvedZone> zones, rn::FrameOverride::Wet& o) {
    bool own = false;
    for (std::size_t i = 0; i < zones.size() && i < rn::kWeatherZones; ++i) {
        o.zone[i][0] = o.film; o.zone[i][1] = o.share;
        const Wetness* w = world.get_read<Wetness>(zones[i].entity);
        if (w == nullptr) continue;
        const rn::FrameOverride::Wet z = wet_surfaces(w, o.fine);
        o.zone[i][0] = z.film; o.zone[i][1] = z.share;
        own = own || z.film != o.film || z.share != o.share;
    }
    if (own) o.zones = static_cast<std::uint32_t>(std::min<std::size_t>(zones.size(), rn::kWeatherZones));
}

// The wind the drops round the camera fall in: a front takes hold of them within about a second.
Vec3 rain_wind(const ResolvedWeather& w, double seconds, const GustPlace& scene, const WindWay& way, Vec3 eye, const rn::FrameOverride::GustGround& ground) {
    const GustField f = gust_field(w, seconds, scene, way);
    if (!f.active) return wind_at(w, seconds);
    const double x = static_cast<double>(eye.x), z = static_cast<double>(eye.z);
    return wind_of(w, gust_answer(f, x, z, {2.0f, 0.9f}, ground.at(x, z)));
}

// The map from above for what falls around the camera (manual 38, "Under a roof"): straight down where snow lies, else along the rain's
// mean fall in whole degrees, so a gust draws no new map. `at_eye`: the weather at the camera, null without a Weather.
rn::WaterWeatherTier tier_of(const rn::RenderSettings& settings, const Weather* w) {
    const auto asked = settings.quality_weather_tier != 255 ? static_cast<rn::WaterWeatherTier>(settings.quality_weather_tier) : w != nullptr ? static_cast<rn::WaterWeatherTier>(w->tier) : rn::WaterWeatherTier::Auto;
    return rn::resolve_water_weather_tier(asked, settings);
}
rn::OverheadRequest cover_request(const rn::RenderSettings& settings, const Weather* w, bool snow, bool wet, bool rain, const ResolvedWeather* at_eye) {
    rn::OverheadRequest q;
    if (!settings.overhead_map || (!snow && !wet && !rain)) return q;
    const rn::WaterWeatherTier tier = tier_of(settings, w);
    const bool low = tier == rn::WaterWeatherTier::Low, high = tier == rn::WaterWeatherTier::High;
    q.active = true;
    const bool lies = snow || wet;  // on every surface in view, where the drops fall round the camera
    q.size = lies ? (high ? 1024u : low ? 256u : 512u) : high ? 512u : 256u;
    q.half_extent = lies ? (high ? 192.0f : low ? 64.0f : 128.0f) : high ? 64.0f : low ? 32.0f : 48.0f;
    q.recentre = 0.125f * q.half_extent;
    if (!snow && at_eye != nullptr) {
        const double lean = std::round(std::atan2(static_cast<double>(kRainDrift * at_eye->wind_speed), static_cast<double>(kRainFall)) * 180.0 / kPi) * kPi / 180.0;
        const Vec3 along = wind_vector(static_cast<float>(std::sin(lean)), std::round(at_eye->wind_direction));
        q.direction = {along.x, static_cast<float>(-std::cos(lean)), along.z};
    }
    return q;
}

// The lee and the ridges round the camera, kept while the camera stays within a node and the ground and the wind's direction hold.
void SkySource::ground_gusts(ecs::World& world, const ResolvedWeather& now, Vec3 eye, rn::FrameOverride& o) {
    constexpr std::uint32_t side = rn::FrameOverride::GustGround::kSide;
    const std::uint64_t version = now.gust_shelter > 0 ? ground_version(world) : 0;
    if (version == 0) return;
    const schema::Vec3d at = zone_position(world, eye), zero = zone_position(world, {});
    const auto corner = [](double v) { return core::saturate_cast<std::int64_t>(std::floor(v / static_cast<double>(kExposureNode))) - static_cast<std::int64_t>(side / 2 - 1); };
    const GustGroundKey key{world.id(), version, corner(at.x), corner(at.z), now.wind_direction, now.gust_shelter};
    if (!(key == gust_ground_key_)) {
        std::vector<float> open(std::size_t{side} * side);
        ground_exposures(world, key.x, key.z, side, o.gusts.towards_x, o.gusts.towards_z, open);
        for (std::size_t i = 0; i < open.size(); ++i) gust_ground_[i] = static_cast<std::uint8_t>(std::clamp((1.0f + (open[i] - 1.0f) * now.gust_shelter) * 170.0f + 0.5f, 0.0f, 255.0f));
        gust_ground_key_ = key;
    }
    o.gust_ground.present = true;
    o.gust_ground.first[0] = static_cast<double>(key.x) * static_cast<double>(kExposureNode) - zero.x;
    o.gust_ground.first[1] = static_cast<double>(key.z) * static_cast<double>(kExposureNode) - zero.z;
    std::memcpy(o.gust_ground.exposure, gust_ground_.data(), sizeof o.gust_ground.exposure);
}

// The way of the wind the simulation keeps, at its clock. Where no simulation keeps one (a preview), a wind written over moves the clouds and the
// gusts on from where they are, and a still, a step back in time or another world takes the way from step 0 (manual 38, "The way of the wind")
void SkySource::blow_on(const ecs::World& world, const Weather* we, ecs::Entity entity, const rn::RenderSettings& settings, double seconds) {
    Shared& sh = *shared_;
    const auto [step, step_hz] = render_clock(settings);
    const Weather blowing = we != nullptr ? *we : Weather{};
    const WeatherWay* held = we != nullptr ? world.get_read<WeatherWay>(entity) : nullptr;
    const bool counted = held != nullptr && held->counted;
    const bool whole = settings.sim_base_hz != 0 && (settings.fixed_frames || !(settings.sim_alpha < 1));
    const double blown = whole ? static_cast<double>(step) / static_cast<double>(step_hz) : seconds;
    const bool anchored = !drift_started_ || seconds < drift_seconds_ || sh.still_resets != drift_resets_ || drift_world_ != world.id();
    WindWay way = wind_way(blowing, held, blown, step_hz);
    if (anchored || counted) {
        drift_shift_ = {};
    } else {
        const WindWay before = wind_way(drift_weather_, nullptr, blown, step_hz);
        for (std::size_t k = 0; k < 2; ++k) {
            drift_shift_.wind[k] += way.wind[k] - before.wind[k];
            drift_shift_.air[k] += way.air[k] - before.air[k];
        }
        drift_shift_.length += way.length - before.length;
    }
    for (std::size_t k = 0; k < 2; ++k) {
        way.wind[k] -= drift_shift_.wind[k];
        way.air[k] -= drift_shift_.air[k];
    }
    way.length -= drift_shift_.length;
    sh.way = way;
    if (drift_world_ != world.id()) { sh.ground.reset(); land_build_.reset(); }
    drift_anew_ = drift_anew_ || anchored;
    drift_weather_ = blowing;
    drift_world_ = world.id();
    drift_started_ = true;
    drift_seconds_ = seconds;
    drift_resets_ = sh.still_resets;
}

// Where the rain of single clouds falls and how wet it left the ground, for the frame's shaders; `drawn` false: nothing falls in the picture.
void SkySource::show_showers(rn::Renderer& r, const Wetness* wet, float sun, const schema::Vec3d& eye, bool drawn) {
    Shared& sh = *shared_;
    const CloudSky& sky = sh.rain_sky;
    const ResolvedWeather& w = sky.weather;
    const bool falls = w.rain_from_clouds > 0;
    rn::RainShowers s;
    std::copy_n(sky.drift, 2, s.drift);
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    s.trail[0] = wind.x * static_cast<float>(kRainTrails); s.trail[1] = wind.z * static_cast<float>(kRainTrails);
    s.base = rain_base(w);
    s.coverage = w.cloud_coverage;
    const RainOver most = rain_most(sky);
    s.most_coverage = most.coverage;
    s.highest_base = most.base;
    s.seed = rain_fold_seed(w.seed);
    const double at[3] = {eye.x, eye.y, eye.z};
    if (falls) {
        s.from_clouds = drawn ? w.rain_from_clouds : 0.0f;
        s.at_camera = rain_share_at(sky, at[0], at[1], at[2]);
    }
    if (wet != nullptr && (wet->level_gap > 0 || wet->water_gap > 0)) {
        s.between[0] = std::clamp(wet->level - wet->level_gap, 0.0f, 1.0f);
        s.between[1] = std::clamp(wet->water - wet->water_gap, 0.0f, 1.0f) * std::clamp(wet->puddles, 0.0f, 1.0f);
        const RainTrail trail = trail_of(*wet, sky, sun);
        s.soaks = trail.rates.soaks[0];
        s.dries = trail.rates.dries[0];
        std::copy_n(trail.wind, 2, s.wet_wind);
        std::copy_n(trail.aside, 2, s.wet_aside);
        s.wet_coverage = trail.coverage;
        const std::array<float, 2> left = rain_trail(sky, trail, at[0], at[1], at[2]);
        std::copy_n(left.data(), 2, s.trail_at_camera);
    }
    if (s.from_clouds > 0) {
        // what the camera's own shower takes beside the rain that falls all over, which the medium holds
        const ResolvedWeather here = blend_zones_world(w, sky.zones, eye);
        s.haze = std::max(static_cast<float>(rain_extinction(static_cast<double>(rain_here(sky, here, eye))) - rain_extinction(static_cast<double>(rain_even(here)))), 0.0f);
        s.haze_reach = kShowerReach;
    }
    sh.showers = r.frame_override().showers = s;
}
// Once the clouds of the frame are known: the weather map, where one stands, and the haze for as much as the clouds' march does not draw.
void SkySource::map_showers(rn::Renderer& r, float unmarched) {
    Shared& sh = *shared_;
    const std::uint32_t index = sh.cloud_map != 0 && !sh.cloud_field ? r.texture_index(sh.cloud_map) : 0u;
    sh.showers.map = index != 0 ? r.device().bindless_alias(index, r::kBindlessGlobalWindow) : 0u;
    std::copy_n(sh.map_corner, 2, sh.showers.corner);
    const core::Vec3d at = r.world_origin_double();
    float land[7][4];
    sh.land_block(at.x, at.z, land);
    std::copy_n(&land[0][0], 12, &sh.showers.land[0][0]);
    const std::uint32_t ground = land[0][2] > 0 ? r.texture_index(sh.cloud_ground) : 0u;
    if (ground == 0) std::fill_n(&sh.showers.land[0][0], 12, 0.0f);
    set4(sh.showers.land[3], land[3][0], land[3][1], land[4][2], static_cast<float>(ground != 0 ? r.device().bindless_alias(ground, r::kBindlessGlobalWindow) : 0u));
    sh.showers.haze *= unmarched;
    r.frame_override().showers = sh.showers;
}

void SkySource::begin_frame(rn::Renderer& r, ecs::World& world, const rn::RenderSettings& settings) {
    JAGE_PROFILE_ZONE("weather.render.begin", "weather");
    Shared& sh = *shared_;
    rn::FrameOverride& o = r.frame_override();
    ecs::Entity weather_entity{};
    const Weather* we = find_weather(world, &weather_entity);
    const Sky* sky_ptr = find_sky(world);
    sh.sky = sh.weather = sh.volumetric = sh.layer = sh.rain = sh.rain_hits = false;
    unsettled_ = sh.pipeline_waits = mist_->waits = false;
    sh.shadow_share = 1;
    sh.zones.clear();
    o.rain_rings = -1;
    o.showers = sh.showers = {};
    sh.rain_sky = {};
    sh.rain_even = sh.rain_between = 0;
    sh.zone_types[0] = 1;
    sh.zone_types[1] = 0;
    sh.zone_count = 0;
    o.fog_zone_count = 0;
    o.fog_shafts = 0;
    o.mist_volume = 0;
    o.shaft_clouds = {};
    o.snow = lying_snow(find_snow(world));
    const bool snow = o.snow.amount > 0;
    o.wet = wet_surfaces(settings.rain_wetness ? find_wetness(world) : nullptr, tier_of(settings, we) == rn::WaterWeatherTier::High);
    rn::OverheadRequest above = cover_request(settings, we, snow, o.wet.any(), false, nullptr);
    r.request_overhead(above);
    stats_.overhead = above.active;
    o.shaft_layer_map = 0;
    o.shaft_land = {};
    stats_.sky = stats_.layer_clouds = stats_.volumetric_clouds = stats_.rain = false;
    o.active = o.light = o.sky = o.sky_clouds = o.fog = o.fog_scene_light = o.wind = false;
    o.gusts = {};
    o.wind_way = -1;
    o.gust_ground.present = false;
    o.environment_air = o.environment_air_shown = air_change_;
    o.fog_layer[0] = 0; o.fog_layer[1] = 150; o.fog_layer[2] = 0; o.fog_layer[3] = 0;
    sh.fog_layer[0] = 0; sh.fog_layer[1] = 150;
    const Features fx = features(r);
    fx.mist->retire_maps(r.frame_index());
    fx.clouds->active = fx.shadows->active = fx.rain->active = fx.mist->active = mist_->on = false;
    r.set_sky_deck({});
    o.sky_fade_frames = 0;
    o.ambient_scale = 1;
    if (sky_ptr == nullptr && !has_regions(world)) gpu_bake_ = false;
    const rn::ViewEffects& shown_effects = settings.effects;
    const double seconds = render_seconds(settings);
    const auto [step, step_hz] = render_clock(settings);
    if (we != nullptr || sky_ptr != nullptr || has_regions(world)) blow_on(world, we, weather_entity, settings, seconds);
    const WindWay& way = sh.way;
    // the scenery's sway follows the world's wind with its gusts (manual 15, "Wind sway")
    sh.gust_place = gust_place(world);
    const auto present_wind = [&](const ResolvedWeather& now, Vec3 at) {
        const double moment = shown_effects.motion ? seconds : 0.0;
        const WindWay carried = shown_effects.motion ? way : WindWay{};
        o.gusts = gust_field(now, moment, sh.gust_place, carried);
        const Vec3 air = o.gusts.active ? wind_vector(now.wind_speed, now.wind_direction) : wind_at(now, moment);
        o.wind_way = std::max(carried.length, 0.0);
        if (o.gusts.active) ground_gusts(world, now, at, o);
        o.wind = true;
        o.wind_velocity[0] = air.x; o.wind_velocity[1] = air.y; o.wind_velocity[2] = air.z;
    };
    // the neutral light in a view without sky, clouds, fog and rain: nothing of the weather is seen but its wind
    const bool sky_seen = settings.view == nullptr || settings.view->camera.clear_flags == rn::CameraClearFlags::Skybox;
    if (settings.neutral_light && !sky_seen && !shown_effects.clouds && !shown_effects.fog && !shown_effects.precipitation) {
        if (we == nullptr || settings.quality_clouds == static_cast<std::uint8_t>(CloudTier::Off) ||
            (settings.quality_clouds == 255 && we->cloud_tier == CloudTier::Off)) drop_clouds(r, fx);
        if (we != nullptr && shown_effects.motion) {
            const rn::ExtractedCamera at = r.upcoming_camera(world, settings);
            present_wind(resolve(*we, step, step_hz), {at.world.m[12], at.world.m[13], at.world.m[14]});
        }
        return;
    }
    if (we == nullptr && sky_ptr == nullptr && !has_regions(world)) { drop_air(); drop_clouds(r, fx); return; }
    const Sky world_sky = sky_ptr != nullptr ? *sky_ptr : Sky{};
    const rn::ExtractedCamera viewer = r.upcoming_camera(world, settings);
    const float requested_ev = presentation_ev100(r, viewer, present_ev_);
    const Vec3 eye = viewer.valid ? Vec3{viewer.world.m[12], viewer.world.m[13], viewer.world.m[14]} : Vec3{0, 2, 0};
    const RegionBlend regions = regions_at(world, eye);
    const RegionBlend region_stairs = regions.quantized();
    // the sun follows the camera, the air behind the tables its stairs
    const auto place = [&](const RegionBlend& at, const RegionBlend& stairs) {
        Sky local = world_sky, air = world_sky;
        at.apply(local);
        stairs.apply(air);
        local.turbidity = air.turbidity; local.rayleigh = air.rayleigh; local.ozone = air.ozone; local.aerosol_tint = air.aerosol_tint;
        return local;
    };
    const Sky sky = place(regions, region_stairs);
    o.ambient_scale = regions.ambient_scale;
    ResolvedWeather weather, stepped;
    if (we != nullptr) {
        weather = resolve(*we, step, step_hz);
        stepped = resolve_quantized(*we, step, step_hz);
    }
    const ResolvedWeather world_stepped = stepped;
    regions.apply(weather);
    region_stairs.apply(stepped);
    // the bases rise over the day, the bake's in sixteenths of the way
    const float day_share = we != nullptr && weather.cloud_day_rise > 0 ? cloud_day_share(hours_at(sky, step, step_hz)) : 0.0f;
    raise_clouds(weather, {}, day_share);
    raise_clouds(stepped, {}, std::round(day_share * 16.0f) / 16.0f);
    if (air_world_ != world.id()) {
        drop_air();
        air_world_ = world.id();
        previous_sun_ = {};
        jumped_ = true;
        sky_interval_ = 0;
    }
    const ShownAir& on_screen = frame_air(atmosphere_of(sky, stepped), stepped, settings);
    const std::shared_ptr<const AtmosphereTables> tables = on_screen.tables;
    stepped = on_screen.weather;
    o.environment_air = air_change_;
    o.environment_air_shown = air_shown_;
    Frame f = resolved_frame(sky_ptr != nullptr || regions.present ? &sky : nullptr, weather, stepped, step, step_hz, seconds, requested_ev, tables.get());
    sh.seconds = seconds;
    sh.world = world.id();
    sh.weather = f.weather;
    if (f.weather) present_wind(f.resolved, eye);
    sh.sky = f.sky;
    // a transition's next two stairs on a worker, so the frame that reaches one finds its tables; none while an air is on its way, so builds never queue
    const bool ahead_too = settings.sky_table_prefetch && !air_asked_;
    if (we != nullptr && ahead_too) for (const auto weather_stairs = resolve_stairs(*we, step, step_hz); ResolvedWeather next : weather_stairs.ahead) {
        region_stairs.apply(next);
        ask_air(atmosphere_of(sky, next), settings.fixed_frames);
    }
    // and the stair a moving camera reaches in a region's band
    const double elapsed = seconds - region_seconds_;
    if (regions.present && ahead_too && elapsed > 0 && elapsed < 1) {
        const float reach = static_cast<float>(kRegionLeadSeconds / elapsed);
        const Vec3 ahead{eye.x + (eye.x - region_eye_.x) * reach, eye.y + (eye.y - region_eye_.y) * reach, eye.z + (eye.z - region_eye_.z) * reach};
        const RegionBlend there = regions_at(world, ahead).quantized();
        ResolvedWeather next = world_stepped;
        there.apply(next);
        ask_air(atmosphere_of(place(there, there), next), settings.fixed_frames);
    }
    region_eye_ = eye;
    region_seconds_ = seconds;
    o.active = true;
    // the weather zones: the fog along every view ray, the clouds' cover and the rain where it falls; the zones within the reach of the
    // frame's camera (its far plane, the fog's range, the clouds' march) draw, the nearest kWeatherZones of them when more
    const core::Vec3d flat_so = r.scene_origin_flat();
    const schema::Vec3d world_eye{static_cast<double>(eye.x) + flat_so.x, static_cast<double>(eye.y) + flat_so.y, static_cast<double>(eye.z) + flat_so.z};
    sh.outside = f.resolved;
    stats_.weather_zones_total = stats_.weather_zones_reached = 0;
    float camera_sun_scale = f.resolved.sun_light_scale;
    if (f.weather) {
        std::vector<ResolvedZone> all = zones_at(world, step, step_hz, false);
        ResolvedWeather lifted_by = f.resolved;
        raise_clouds(lifted_by, all, day_share);
        if (!all.empty()) camera_sun_scale = blend_zones_world(f.resolved, all, world_eye).sun_light_scale;
        bool cloudy = f.resolved.cloud_coverage > 0.001f || f.resolved.second_coverage > 0.001f;
        for (const ResolvedZone& z : all) cloudy = cloudy || z.weather.cloud_coverage > 0.001f;
        for (const ResolvedZone& z : all) {
            sh.zone_types[0] = std::min(sh.zone_types[0], z.weather.cloud_type);
            sh.zone_types[1] = std::max(sh.zone_types[1], z.weather.cloud_type);
        }
        const double reach = zone_reach(viewer.valid ? viewer.camera.far_plane : 1000.0f, fog_medium(stepped), cloudy);
        std::size_t reached = 0;
        for (const std::size_t i : zones_in_reach_world(all, world_eye, reach, rn::kWeatherZones, &reached)) sh.zones.push_back(all[i]);
        stats_.weather_zones_total = static_cast<std::uint32_t>(all.size());
        stats_.weather_zones_reached = static_cast<std::uint32_t>(reached);
        if (reached > rn::kWeatherZones) warn_zones(world, reached);
        sh.zone_count = static_cast<std::uint32_t>(sh.zones.size());
        for (std::uint32_t i = 0; i < sh.zone_count; ++i) sh.zone_records[i] = zone_record(sh.zones[i], 0);
        sh.zone_fog_base = fog_medium(stepped);
        o.fog_zone_count = sh.zone_count;
        o.fog_zone_base = sh.zone_fog_base;
        for (std::uint32_t i = 0; i < sh.zone_count; ++i) o.fog_zones[i] = sh.zone_records[i];
        if (settings.rain_wetness) wet_zones(world, sh.zones, o.wet);
        sh.all_zones = std::move(all);
    }
    const Vec3 mean_wind = f.weather ? wind_vector(f.resolved.wind_speed, f.resolved.wind_direction) : Vec3{0, 0, 0};
    sh.flat_origin[0] = flat_so.x;
    sh.flat_origin[1] = flat_so.z;
    const bool anchored = std::exchange(drift_anew_, false);
    for (std::size_t k = 0; k < 2; ++k) {
        sh.drift[k] = sh.flat_origin[k] - way.wind[k];
        sh.moist[k] = 0.0 - way.air[k];
    }
    const bool live = r.awaiting_assets() && !r.whole_frames();
    // the land under the clouds, whose rain falls where no sky is drawn too
    bool any_clouds = f.weather && (f.resolved.cloud_coverage > 0.001f || f.resolved.second_coverage > 0.001f);
    for (const ResolvedZone& z : sh.zones) any_clouds = any_clouds || z.weather.cloud_coverage > 0.001f;
    if (any_clouds && f.resolved.cloud_form != CloudForm::Field) {
        if (anchored && live && (sh.ground == nullptr || sh.ground->ground != cloud_ground(world))) {
            sh.ground.reset();  // another world's land, or one on its way
            land_build_.reset();
        }
        update_land(world, f.resolved, r.whole_frames() || (anchored && !live));
    } else {
        sh.ground.reset();
        land_build_.reset();
    }
    const bool land_waits = live && land_build_ != nullptr && sh.ground == nullptr;
    unsettled_ = land_waits;
    const bool weather_fog = f.weather && f.resolved.fog_source == FogSource::Weather;
    if (f.weather) {
        sh.rain_sky = sh.sky_of(f.resolved, sh.zones);
        sh.rain_even = rain_even(f.resolved);
        sh.rain_between = f.resolved.rain - f.resolved.rain_from_clouds;
        if (rain_wants_clouds(*we, f.resolved)) warn_thin_cover(world, f.resolved);
        o.fog = weather_fog && !sh.fog_off;
        o.fog_density = fog_medium(f.resolved);
        // the opaques take the medium the sky and the clouds take: Rayleigh's and the aerosol's layers (the sky-view table below)
        const Atmosphere& medium = tables->atmosphere;
        rn::set_fog_medium(o, medium);
        if (regions.present) o.fog_layer[0] = std::max(0.0f, f.resolved.fog_layer_density);
        // the fog layer beside them with its own scale height (manual 38, "The fog layer")
        sh.fog_layer[0] = o.fog_layer[0];
        sh.fog_layer[1] = o.fog_layer[1];
        o.fog_sky_view = 0;
        const Vec3 wind = rain_wind(f.resolved, seconds, sh.gust_place, way, eye, o.gust_ground);
        sh.rain_amount = rain_around(sh.rain_sky, world_eye, kImpactsRain);
        sh.rain_density = settings.rain_density;
        sh.wind[0] = wind.x; sh.wind[1] = wind.y; sh.wind[2] = wind.z;
        sh.rain = rain_around(sh.rain_sky, world_eye, kSheetReach) > 0.01f;
    }
    // a debug view shows surfaces: no rain and no clouds over them
    const bool surfaces_only = rn::shader_debug_view(settings) != 0;
    const bool rain_seen = sh.rain && shown_effects.precipitation;
    sh.rain_drops = settings.rain_drops;
    sh.rain_hits = rain_seen && settings.rain_impacts && !surfaces_only;
    fx.rain->active = rain_seen && (settings.rain_drops || sh.rain_hits) && !surfaces_only;
    if (f.weather) show_showers(r, settings.rain_wetness ? find_wetness(world) : nullptr, sun_on_ground(f.sky ? &sky : nullptr, f.resolved, step, step_hz), world_eye, shown_effects.precipitation && !surfaces_only);
    sh.rain_drawn = 0;
    if (fx.rain->active || (f.weather && o.wet.any())) {
        const ResolvedWeather here = blend_zones_world(f.resolved, sh.zones, world_eye);
        if (!snow) above = cover_request(settings, we, false, o.wet.any(), fx.rain->active, &here);
        above.readback = above.active && fx.rain->active && sh.rain_hits;
        r.request_overhead(above);
        stats_.overhead = above.active;
    }
    if (sh.rain_hits) {
        o.rain_rings = std::clamp(f.resolved.rain, 0.0f, 1.0f);
        const Basis at = basis_of(viewer.world);
        const rn::Mat4 lens = rn::camera_projection(viewer.camera, static_cast<float>(std::max(settings.width, 1u)) / static_cast<float>(std::max(settings.height, 1u)));
        ImpactInput in;
        in.depths = viewer.valid && !viewer.camera.orthographic && above.active ? &r.overhead_depths() : nullptr;
        in.sky = &sh.rain_sky;
        in.amount = sh.rain_amount;
        in.tier = tier_of(settings, we);
        in.decals = settings.rain_decals && !snow;
        in.picture = seconds;
        in.seconds = settings.sim_base_hz == 0 ? seconds : static_cast<double>(sim::Clock{step_hz, 0, step}.elapsed_ns(step)) / 1e9;
        in.clock = {step, step_hz};
        in.flat_origin = {flat_so.x, flat_so.y, flat_so.z};
        in.eye[0] = static_cast<double>(eye.x); in.eye[1] = static_cast<double>(eye.y); in.eye[2] = static_cast<double>(eye.z);
        in.yaw = std::atan2(at.forward.x, -at.forward.z);
        in.pitch = std::asin(std::clamp(at.forward.y, -1.0f, 1.0f));
        in.half_fov = std::atan(1.0f / std::max(std::fabs(lens.m[0]), 1e-3f));
        in.effect = we->rain_impact_effect;
        sh.impacts.update(world, in, g_rain_water.load(std::memory_order_acquire));
    } else {
        sh.impacts.stop();
    }
    stats_.rain = rain_seen;
    if (we != nullptr && !rain_seen && viewer.valid) (void)fx.rain->ready(r);
    // Use the display units of the table on screen, even while its replacement builds.
    const auto present = [&](float ev100) {
        o.exposure_ev100 = sh.table_ev100 = ev100;
        sh.cloud_ev100 = requested_ev;
        if (ev100 != requested_ev) {
            const float display = display_scale(ev100);
            const float scale = display / f.display;
            f.display = display;
            for (Vec3* c : {&f.haze, &f.sun_color, &f.moon_color}) *c = {c->x * scale, c->y * scale, c->z * scale};
        }
        if (!f.weather) return;
        o.fog_color[0] = f.haze.x; o.fog_color[1] = f.haze.y; o.fog_color[2] = f.haze.z;
    };
    if (!f.sky) {
        // no sky lights the air: the haze takes the light the scene has (manual 38, "Without a Sky")
        const Vec3 albedo = air_albedo(tables->atmosphere);
        o.fog_scene_light = true;
        o.fog_albedo[0] = albedo.x; o.fog_albedo[1] = albedo.y; o.fog_albedo[2] = albedo.z;
        present(requested_ev);
        drop_clouds(r, fx);
        return;
    }

    // the sky-view table: rebuilt when the sun has moved a quantum, the camera a step in altitude, or the weather a stair
    const float cam_y = static_cast<float>(world_eye.y);
    const Atmosphere& air = tables->atmosphere;
    const bool layered = air.fog_layer > 0;
    const float layer_height = static_cast<float>(air.fog_layer_height);
    const auto step_of = [&](float y) { return layered ? layer_altitude(y, layer_height) : y < kAltitudeStep ? 2.0f : std::floor(y / kAltitudeStep) * kAltitudeStep; };
    float altitude = step_of(cam_y);
    ++frame_;
    const float risen = std::fabs(cam_y - last_y_);
    last_y_ = cam_y;
    climb_ = risen < 0.25f * kAltitudeStep ? climb_ + (risen - climb_) * 0.125f : 0.0f;
    jumped_ = jumped_ || risen >= 0.25f * kAltitudeStep || r.camera_cut_pending() || r.environment_stands() || viewer.entity != last_viewer_ || viewer.camera.history_epoch != last_epoch_;
    last_viewer_ = viewer.entity;
    last_epoch_ = viewer.camera.history_epoch;
    // frames that follow each other: the table keeps its altitude until the camera is a quarter step past it, a new one builds on the pool
    const bool spread = settings.environment_amortised && !table_.empty();
    if (spread && altitude != lut_altitude_) {
        const float margin = 0.25f * (layered ? std::min(layer_height * 0.25f, kAltitudeStep) : kAltitudeStep);
        if (step_of(cam_y - margin) == lut_altitude_ || step_of(cam_y + margin) == lut_altitude_) altitude = lut_altitude_;
    }
    const double az = dm::atan2(static_cast<double>(f.sun.z), static_cast<double>(f.sun.x)) * 180.0 / kPi;
    const double el = dm::asin(std::clamp(static_cast<double>(f.sun.y), -1.0, 1.0)) * 180.0 / kPi;
    const double qaz = std::round(az / kQuantumDegrees), qel = std::round(el / kQuantumDegrees);
    const Vec3 sun_q = direction_of(qaz * kQuantumDegrees, qel * kQuantumDegrees);
    // the moon on its own quantum, opposite the sun's at full moon
    const double maz = std::round(dm::atan2(static_cast<double>(f.moon.z), static_cast<double>(f.moon.x)) * 180.0 / kPi / kQuantumDegrees);
    const double mel = std::round(dm::asin(std::clamp(static_cast<double>(f.moon.y), -1.0, 1.0)) * 180.0 / kPi / kQuantumDegrees);
    const Vec3 moon_q = full_moon(sky) ? Vec3{-sun_q.x, -sun_q.y, -sun_q.z} : direction_of(maz * kQuantumDegrees, mel * kQuantumDegrees);
    // the air beneath the staircase's clouds keeps their share of the bodies' light (manual 38, "The air under the clouds")
    const CloudShade shade = cloud_shade(stepped);
    // the moon only keys the table while it lights it; the airglow goes with the night sky's switches
    const float airglow = sky.night_sky && settings.sky_night ? sky.airglow : 0.0f;
    // the air by the tables on screen, not the authored values: a changed one rebuilds and bakes once, when its tables arrive
    // a share of the moon's light in the sky keys every table and bake with it; the whole of it keeps the keys of before
    const float moon_share = moon_sky_share(sky);
    const std::uint64_t medium_key = moon_share == 1.0f ? atmosphere_cache_key(air) : hash_floats(&moon_share, 1, atmosphere_cache_key(air));
    // Measure the turn along the arc. Independent azimuth and elevation bins can change on adjacent frames.
    const float turn = std::hypot(f.sun.x - previous_sun_.x, f.sun.y - previous_sun_.y, f.sun.z - previous_sun_.z);
    previous_sun_ = f.sun;
    const bool stop = turn == 0 && sun_interval_ != 0;
    const bool sun_cut = turn * turn >= 0.002f;
    if (sun_cut) ++sun_arc_;
    if (jumped_ || sun_cut) {
        sun_sample_ = sun_interval_ = 0;
    } else if (turn > 0 && (sun_interval_ == 0 || frame_ - sun_sample_ >= sun_interval_)) {
        const float span = static_cast<float>(kQuantumDegrees * kPi / 180.0) / turn;
        sun_interval_ = static_cast<std::uint32_t>(std::clamp(std::round(span), 1.0f, static_cast<float>(rn::kEnvironmentFadeFrames)));
        sun_sample_ = frame_;
        bake_sun_ = f.sun;
        bake_moon_ = f.moon;
    } else if (stop) {
        // The last hour stays due even when it lies inside the interval.
        bake_sun_ = f.sun;
    }
    o.sky_fade_frames = sun_interval_;
    if (stop) sun_interval_ = 0;
    const bool sampled = sun_sample_ != 0;
    if (sampled && turn == 0) bake_moon_ = f.moon;
    const Vec3 table_sun = sampled ? bake_sun_ : sun_q, table_moon = sampled ? bake_moon_ : moon_q;
    const Vec3 moon_key = moon_in_table(sky, table_sun, table_moon) ? table_moon : Vec3{};
    const std::uint64_t table_seed = sampled ? hash_floats(&table_sun.z, 1, 0xBA4E ^ medium_key) : medium_key;
    const float key_in[] = {sampled ? table_sun.x : static_cast<float>(qaz), sampled ? table_sun.y : static_cast<float>(qel), altitude,
                            moon_key.x, moon_key.y, moon_key.z, sky.sun_illuminance, sky.moon_illuminance, requested_ev,
                            static_cast<float>(shade.base), static_cast<float>(shade.top), static_cast<float>(shade.light), static_cast<float>(shade.beam), airglow};
    const std::uint64_t key = hash_floats(key_in, std::size(key_in), 0x5CA1E ^ table_seed);
    // frames that follow each other bake on coarser steps: a scale height of the layer, else 250 m (the probe moves 0.3 to 1 percent a table step)
    float bake_in[std::size(key_in)];
    std::copy(std::begin(key_in), std::end(key_in), bake_in);
    const auto bake_step_of = [&](float a) { return layered && a < 8.0f * layer_height ? std::floor(a / layer_height) * layer_height : std::floor(a / kAltitudeStep) * kAltitudeStep; };
    float bake_altitude = bake_step_of(altitude);
    // and keep the shown bake's step until the camera is a quarter of it past, on both paths
    if (settings.environment_amortised && bake_altitude_ >= 0 && bake_altitude != bake_altitude_) {
        const float margin = 0.25f * (layered && bake_altitude < 8.0f * layer_height ? layer_height : kAltitudeStep);
        if (bake_step_of(step_of(cam_y - margin)) == bake_altitude_ || bake_step_of(step_of(cam_y + margin)) == bake_altitude_) bake_altitude = bake_altitude_;
    }
    if (settings.environment_amortised) bake_in[2] = bake_altitude;
    const std::uint64_t bake_key = settings.environment_amortised ? hash_floats(bake_in, std::size(bake_in), 0xBA4E ^ table_seed) : key;
    // the tier (manual 38, "Quality tiers"): Weather.tier, then the profile's; Auto clouds are the layer at Low, the march at quarter resolution there
    const rn::WaterWeatherTier quality = tier_of(settings, f.weather ? we : nullptr);
    if (!gpu_ && settings.sky_gpu_tables) gpu_ = std::make_unique<rn::GpuSkyTables>(r);
    bool gpu_ok = settings.sky_gpu_tables && gpu_ && gpu_->available();
    if (gpu_ok) {
        // on the GPU the table follows the sun, the moon and the camera as they are
        const Vec3 sun_t = f.sun;
        const Vec3 moon_t = full_moon(sky) ? Vec3{-f.sun.x, -f.sun.y, -f.sun.z} : f.moon;
        const float alt_t = std::max(1.0f, cam_y);
        const Vec3 moon_kt = moon_in_table(sky, sun_t, moon_t) ? moon_t : Vec3{0, 0, 0};
        float exact_in[std::size(key_in)];
        std::copy(std::begin(key_in), std::end(key_in), exact_in);
        exact_in[0] = sun_t.x; exact_in[1] = sun_t.y; exact_in[2] = alt_t; exact_in[3] = moon_kt.x; exact_in[4] = moon_kt.y; exact_in[5] = moon_kt.z;
        const std::uint64_t gkey = hash_floats(exact_in, std::size(exact_in), hash_floats(&sun_t.z, 1, 0x6E7 ^ medium_key));
        if (gkey != gpu_key_) {
            const TableTerms terms = table_terms(sky, *tables, sun_t, moon_t, alt_t);
            rn::GpuSkyTables::Request q;
            q.tables = tables;
            q.frame = terms.frame;
            q.first_illuminance = terms.first;
            q.second_illuminance = terms.second;
            q.airglow = airglow;
            q.shade = shade;
            q.scale = static_cast<float>(kPi) * f.display;
            q.ambient = terms.apart;
            q.ambient_frame = terms.ambient_frame;
            q.ambient_first = terms.ambient.first;
            q.ambient_second = terms.ambient.second;
            gpu_ok = gpu_->build(q);
            if (gpu_ok) {
                gpu_key_ = gkey;
                gpu_request_ = q;
                ++stats_.gpu_table_builds;
                // the field form's ambient from the zenith texel, on the CPU as the table it stands for
                const Vec3 z = sky_view_texel(*tables, terms.frame, terms.first, terms.second, shade, airglow, 0, 0);
                gpu_light_ = {requested_ev, terms.frame.horizon, terms.reference, {z.x * q.scale, z.y * q.scale, z.z * q.scale}};
            }
        }
        stats_.table_gpu_ms = gpu_->gpu_ms();
        stats_.table_altitude = gpu_request_.frame.altitude;
        gpu_light_.bake_key = bake_key;
        gpu_light_.bake_altitude = bake_altitude;
    }
    // a failed GPU build draws this frame from the CPU's table
    const bool gpu = gpu_ok;
    stats_.gpu_tables = gpu;
    if (gpu) {
        if (fade_left_ > 0) show(Table{fade_to_}, false);
        gpu_bake_ = true;
        pending_interrupted_ = pending_ != nullptr;
    } else {
        gpu_key_ = 0;
        cpu_table(r, sky, tables, CpuKeys{key, bake_key, bake_altitude, requested_ev, sun_arc_}, table_sun, table_moon, altitude, shade, airglow, spread, settings.fixed_frames, viewer.valid);
        if (key == lut_key_ || !pending_) gpu_bake_ = false;
        stats_.table_altitude = lut_altitude_;
        if (lut_ == 0 || lut_air_ == 0) { present(requested_ev); o.active = f.weather; return; }
    }
    const TableLight& shown = gpu ? gpu_light_ : cpu_light_;
    present(shown.ev100);
    const bool waiting_for_cpu = !gpu && gpu_bake_;
    if (!waiting_for_cpu) bake_altitude_ = shown.bake_altitude;
    if (!waiting_for_cpu) {
        const Vec3 a = baked_.reference, b = shown.reference;
        if (jumped_ || a.x * b.x + a.y * b.y + a.z * b.z <= 0.999f) ++sky_cuts_;
        baked_ = shown;
    }
    o.sky_cuts = sky_cuts_;
    if (gpu || key == lut_key_) jumped_ = false;
    const float display = f.display;
    const std::uint64_t view_texture = gpu ? gpu_->view() : lut_, air_texture = gpu ? gpu_->air() : lut_air_;
    const std::uint64_t ambient_texture = gpu ? gpu_->ambient() : table_ambient_.empty() ? 0 : lut_ambient_;
    // At the cloud base: inside a fog layer the camera's zenith is the fog's glow.
    if (!f.weather || f.resolved.cloud_form != CloudForm::Field) {
        float cloud_in[std::size(key_in)];
        std::copy(std::begin(key_in), std::end(key_in), cloud_in);
        const bool start = !cloud_zenith_key_ || zenith_cut_ != sky_cuts_;
        zenith_cut_ = sky_cuts_;
        const Vec3 sun = zenith_sun_.direction(f.sun, sun_q, start);
        const Vec3 moon = zenith_moon_.direction(f.moon, moon_q, start);
        cloud_in[0] = sun.x; cloud_in[1] = sun.y;
        cloud_in[2] = f.weather ? stepped.cloud_altitude : 1500.0f;
        const Vec3 second = moon_in_table(sky, sun, moon) ? moon : Vec3{};
        cloud_in[3] = second.x; cloud_in[4] = second.y; cloud_in[5] = second.z;
        const std::uint64_t ckey = hash_floats(cloud_in, std::size(cloud_in), hash_floats(&sun.z, 1, 0xC1A0 ^ medium_key));
        if (ckey != cloud_zenith_key_) {
            const TableTerms terms = table_terms(sky, *tables, sun, moon, std::max(1.0f, cloud_in[2]));
            const Vec3 z = sky_view_texel(*tables, terms.frame, terms.first, terms.second, shade, airglow, 0, 0);
            cloud_zenith_ = {z.x, z.y, z.z};
            cloud_zenith_key_ = ckey;
        }
    }
    stats_.table_pending = pending_ != nullptr || fade_left_ > 0;

    // the light the clear sky and the bodies give: the sun's and the moon's irradiance 2 m up without the clouds' share
    const Vec3 ts = transmittance_towards(*tables, 2, f.sun);
    const float e_sun = sky.sun_illuminance * display;
    // the fog layer along each body from sea level: a height y keeps exp(-depth exp(-y / height)) of the light above it
    const double d_sun = layered ? air.fog_layer * fog_layer_column(air, 0, f.sun) : 0.0, d_moon = layered ? air.fog_layer * fog_layer_column(air, 0, f.moon) : 0.0;
    const auto lifted = [&](Vec3 t, double depth, double from, double to, float e) { return lifted_through(t, depth, from, to, e, static_cast<double>(layer_height)); };
    const Vec3 sun_above = lifted(ts, d_sun, 2, std::numeric_limits<double>::infinity(), e_sun);
    const float phase = moon_phase_angle(f.sun, f.moon), moon_lux = sky.moon_illuminance * moon_brightness(phase);
    const float e_moon = moon_lux * display;
    // the clouds
    stats_.tier = static_cast<WaterWeatherTier>(quality);
    // the tier's march (manual 38, "Quality tiers"): half resolution and 128 steps at High, quarter resolution and 96 or 64 steps below
    // the field form's own march: half resolution at Medium too, 56 steps
    sh.cloud_field = f.weather && f.resolved.cloud_form == CloudForm::Field;
    const std::uint32_t tier_span = quality == rn::WaterWeatherTier::High || (sh.cloud_field && quality == rn::WaterWeatherTier::Medium) ? 2u : 4u;
    const std::uint32_t tier_steps = sh.cloud_field ? 56u : quality == rn::WaterWeatherTier::Low ? 64u : quality == rn::WaterWeatherTier::Medium ? 96u : 128u;
    const bool full = sh.cloud_full_resolution || settings.clouds_full_resolution;
    sh.cloud_span = full ? 1u : settings.cloud_march_divisor != 0 ? settings.cloud_march_divisor : tier_span;
    sh.cloud_steps = settings.cloud_march_steps != 0 ? settings.cloud_march_steps : tier_steps;
    sh.cloud_history_span = full ? 1u : settings.cloud_history_divisor == 2 ? 2u : 1u;
    // the clouds' switch (manual 38, "Switches"): the quality key weather.clouds over Weather.cloud_tier, then the tier's
    CloudTier tier = f.weather ? f.resolved.cloud_tier : CloudTier::Layer;
    if (settings.quality_clouds != 255) tier = static_cast<CloudTier>(settings.quality_clouds);
    if (tier == CloudTier::Auto) tier = quality == rn::WaterWeatherTier::Low ? CloudTier::Layer : CloudTier::Volumetric;
    bool zone_clouds = false;
    for (const ResolvedZone& z : sh.zones) zone_clouds = zone_clouds || z.weather.cloud_coverage > 0.001f;
    sh.second = f.weather && f.resolved.second_coverage > 0.001f && f.resolved.cloud_form != CloudForm::Field;
    const bool clouds = f.weather && (f.resolved.cloud_coverage > 0.001f || zone_clouds || sh.second);
    sh.layer = clouds && tier == CloudTier::Layer;
    sh.volumetric = clouds && tier == CloudTier::Volumetric;
    // Ask for the selected tier's map even while the layer stands in for the march.
    if (!sh.cloud_field && (sh.volumetric || sh.layer)) {
        WeatherMapInputs in = weather_map_inputs(stepped);
        if (sh.layer) in.cloud_type = 0.5f;
        update_cloud_map(r, in, static_cast<double>(eye.x) + sh.drift[0], static_cast<double>(eye.z) + sh.drift[1], live, sh.layer);
        if (sh.layer) update_relief(r, live);
        sh.cloud_relief = relief_;
    }
    // no frame of live play waits for the noises or the pipelines: the layer stands until they are there, then the clouds fade in over it
    const bool map_here = sh.cloud_field || (sh.cloud_map != 0 && map_job_ == nullptr);
    const bool waits = sh.volumetric && live && (!clouds_arrived(r, fx) || !map_here);
    if (waits) { sh.volumetric = false; sh.layer = true; }
    sh.cloud_fade = fade_in(waits, sh.volumetric, r.whole_frames());
    unsettled_ = land_waits || (sh.cloud_fade < 1 && !fx.clouds->failed());
    if (live && !sh.cloud_field && (sh.volumetric || sh.layer))
        unsettled_ = unsettled_ || !map_here || (tier == CloudTier::Layer && relief_job_ != nullptr) || map_pending_row_ < WeatherMap::kSize;
    const bool typed = sh.volumetric && !sh.cloud_field;
    sh.coverage = f.weather ? f.resolved.cloud_coverage : 0.0f;
    sh.sunlight = static_cast<float>(shade.light);
    sh.density = f.weather ? f.resolved.cloud_density : 0.0f;
    const float wind_len = std::sqrt(mean_wind.x * mean_wind.x + mean_wind.z * mean_wind.z);
    // a calm keeps the fibres' last frame
    sh.drift_dir[0] = wind_len > 1e-3f ? -mean_wind.x / wind_len : anchored ? 1.0f : static_cast<float>(cirrus_axis_[0]);
    sh.drift_dir[1] = wind_len > 1e-3f ? -mean_wind.z / wind_len : anchored ? 0.0f : static_cast<float>(cirrus_axis_[1]);
    // the cirrus fibres' frame turns with the wind about the camera: its offset takes up the turn there, so the fibres overhead stay put
    const double cax = static_cast<double>(sh.drift_dir[0]), caz = static_cast<double>(sh.drift_dir[1]);
    if (anchored) {
        cirrus_offset_[0] = cirrus_offset_[1] = 0;
    } else if (cax != cirrus_axis_[0] || caz != cirrus_axis_[1]) {
        const double px = static_cast<double>(eye.x) + sh.drift[0], pz = static_cast<double>(eye.z) + sh.drift[1];
        cirrus_offset_[0] = std::fmod(cirrus_offset_[0] + ((px * cirrus_axis_[0] + pz * cirrus_axis_[1]) - (px * cax + pz * caz)) / kCirrusFibreLength, kCirrusFibrePeriod);
        cirrus_offset_[1] = std::fmod(cirrus_offset_[1] + ((-px * cirrus_axis_[1] + pz * cirrus_axis_[0]) - (-px * caz + pz * cax)), kCirrusFibrePeriod);
    }
    cirrus_axis_[0] = cax;
    cirrus_axis_[1] = caz;
    sh.cirrus_offset[0] = cirrus_offset_[0];
    sh.cirrus_offset[1] = cirrus_offset_[1];
    sh.altitude = f.weather ? f.resolved.cloud_altitude : 1500.0f;
    sh.thickness = f.weather ? f.resolved.cloud_thickness : 1800.0f;
    // a cloud leans with the wind: its top 60 s of the mean wind downwind of its base, at most half the typical thickness
    const float lean = std::min(60.0f, 0.5f * sh.thickness / std::max(f.weather ? f.resolved.wind_speed : 0.0f, 1e-3f));
    sh.skew[0] = mean_wind.x * lean / sh.thickness;
    sh.skew[1] = mean_wind.z * lean / sh.thickness;
    sh.seed = f.weather ? f.resolved.seed : 1u;
    sh.cloud_shading = f.weather ? f.resolved.cloud_shading : CloudShading::Shell;
    sh.cloud_light = f.weather ? std::max(f.resolved.cloud_light, 0.0f) : 1.0f;
    sh.types = cloud_type_columns(sh.altitude, sh.thickness);
    if (f.weather) {
        const CloudSky moment = sh.sky_of(f.resolved, sh.zones);
        if (!sh.cloud_field) sh.altitude = cloud_plane(moment, 0);
        sh.second_plane = cloud_plane(moment, 1);
        sh.second_types = cloud_type_columns(f.resolved.second_altitude, f.resolved.second_thickness);
        const float high = std::max(f.resolved.second_thickness, 1.0f), high_lean = std::min(60.0f, 0.5f * high / std::max(f.resolved.wind_speed, 1e-3f));
        sh.second_wind[0] = mean_wind.x * high_lean / high;
        sh.second_wind[1] = mean_wind.z * high_lean / high;
        sh.clouds = f.resolved;
    }
    // the march reads the clouds' places over land and where their bases differ; the lower layer reaches further there than over level country
    sh.on_land = f.weather && clouds && !sh.cloud_field && (sh.ground != nullptr || f.resolved.cloud_spread > 0);
    sh.uneven = sh.ground != nullptr && f.resolved.cloud_altitude_above == CloudHeight::Sea;
    for (const ResolvedZone& z : sh.all_zones) sh.uneven = sh.uneven || z.weather.cloud_altitude != f.resolved.cloud_altitude;
    sh.uneven = sh.uneven && f.weather && clouds && !sh.cloud_field && f.resolved.cloud_altitude_above == CloudHeight::Sea;
    // the detail and the near span: the settings' switches, the detail at Medium and High (manual 38, "Switches")
    sh.cloud_detail = settings.cloud_detail && quality != rn::WaterWeatherTier::Low;
    sh.cloud_near = settings.cloud_near;
    // a deck of stratiform cloud carries an alto layer above it: from a coverage of 0.6, as much as the type is stratiform
    const float deckness = f.weather ? std::clamp((f.resolved.cloud_coverage - 0.6f) / 0.4f, 0.0f, 1.0f) * std::clamp((0.6f - f.resolved.cloud_type) / 0.4f, 0.0f, 1.0f) : 0.0f;
    sh.alto_cover = kAltoShare * deckness;
    sh.alto_steps = !settings.cloud_alto ? 0u : quality == rn::WaterWeatherTier::High ? kAltoStepsHigh : quality == rn::WaterWeatherTier::Medium ? kAltoStepsMedium : 0u;
    sh.cirrus_cover = f.weather ? f.resolved.cirrus : 0.0f;
    sh.cirrus_steps = settings.cloud_cirrus && quality == rn::WaterWeatherTier::High ? kCirrusSteps : 0u;
    sh.far_deck = settings.cloud_far_deck;
    // the clouds' shadows on what the lit shaders draw: the sun's map where the device reads it, the sky's deck in the bake
    sh.deck_on = typed && settings.cloud_shadows && quality != rn::WaterWeatherTier::Low;
    sh.shadow_lights = settings.cloud_shadows;
    const bool layer_shadows = sh.layer && !sh.cloud_field && sh.cloud_map != 0 && (!live || relief_ != 0) && settings.cloud_shadows;
    const bool shadowed = rn::Renderer::cloud_shadow_capable(r.device()) && (layer_shadows || (typed && (settings.cloud_shadows || settings.light_shafts) && quality != rn::WaterWeatherTier::Low));
    // The waiting layer keeps its shadow at the size it already has.
    if (!shadowed) sh.shadow_size = 0;
    else if (!waits) sh.shadow_size = quality == rn::WaterWeatherTier::High ? kShadowHigh : quality == rn::WaterWeatherTier::Medium ? kShadowMedium : kShadowLow;
    if (typed) {
        if (mean_ == 0) {
            if (noise_hold_ == nullptr) { noise_hold_ = shared_noise().noise; noise_load_.reset(); }
            const std::shared_ptr<const CloudNoise>& noise = noise_hold_;
            constexpr std::uint32_t n = CloudNoise::kMeanSize;
            mean_ = r.create_texture("weather-cloud-means", n, n, rn::TextureFormat::RGBAFloat, true, false);
            if (rn::RuntimeTexture* t = r.runtime_texture(mean_)) {
                t->sampler.filter = assets::TextureFilter::Bilinear;
                t->sampler.wrap_u = t->sampler.wrap_v = assets::TextureWrap::Clamp;
                std::vector<schema::Color> pixels(static_cast<std::size_t>(n) * n);
                for (std::size_t i = 0; i < pixels.size(); ++i) pixels[i] = schema::Color{noise->mean[i], 0, 0, 1};
                (void)t->set_pixels(pixels);
                (void)r.apply_texture(mean_);
            }
        }
        sh.cloud_mean = mean_;
        // the shell: the window's types and every zone's in the world moved by the map's spread (in reach or not); the deck: the window's alone
        const auto store = [](const CloudShell& from, float (&out)[2]) { out[0] = from.low; out[1] = from.high; };
        store(cloud_open_shell(sh.sky_of(f.resolved, {}), 0, sh.map_types[0], sh.map_types[1]), sh.deck);
        const float lower = sh.map_types[0] - sh.map_type, higher = sh.map_types[1] - sh.map_type;
        const bool zoned = sh.zone_types[0] <= sh.zone_types[1];
        const float lo = zoned ? std::min(sh.map_types[0], std::clamp(sh.zone_types[0] + lower, 0.0f, 1.0f)) : sh.map_types[0];
        const float hi = zoned ? std::max(sh.map_types[1], std::clamp(sh.zone_types[1] + higher, 0.0f, 1.0f)) : sh.map_types[1];
        store(cloud_shell(sh.sky_of(f.resolved, sh.all_zones), 0, lo, hi), sh.shell);
        const bool first = f.resolved.cloud_coverage > 0.001f || zone_clouds;
        std::fill(std::begin(sh.shells), std::end(sh.shells), 0.0f);
        if (first) std::copy_n(sh.shell, 2, sh.shells);
        if (sh.second) {
            const CloudSky moment = sh.sky_of(f.resolved, {});
            const float from = f.resolved.second_type + lower, to = f.resolved.second_type + higher;
            const CloudShell own = cloud_shell(moment, 1, from, to);
            sh.shells[2] = own.low;
            sh.shells[3] = own.high;
            sh.second_wind[2] = cloud_open_shell(moment, 1, from, to).low;
            sh.shell[0] = first ? std::min(sh.shell[0], own.low) : own.low;
            sh.shell[1] = first ? std::max(sh.shell[1], own.high) : own.high;
        }
    }
    if (!sh.cloud_field && (sh.volumetric || sh.layer)) update_land_textures(r);
    o.fog_sky_view = air_texture;
    o.fog_sky_sun[0] = shown.reference.x; o.fog_sky_sun[1] = shown.reference.y; o.fog_sky_sun[2] = shown.reference.z;
    o.fog_sky_horizon = shown.horizon;
    sh.sky_view = air_texture;
    sh.sky_sun[0] = shown.reference.x; sh.sky_sun[1] = shown.reference.y; sh.sky_sun[2] = shown.reference.z;
    sh.sky_horizon = shown.horizon;
    sh.air[0] = air.rayleigh_scattering.x; sh.air[1] = air.rayleigh_scattering.y; sh.air[2] = air.rayleigh_scattering.z;
    sh.air[3] = static_cast<float>(air.mie_scattering + air.mie_absorption);
    sh.air_heights[0] = static_cast<float>(air.rayleigh_height); sh.air_heights[1] = static_cast<float>(air.mie_height);
    const float sun_scale = f.weather && std::isfinite(camera_sun_scale) ? std::max(0.0f, camera_sun_scale) : 1.0f;
    // the clouds' light at the shell's base and top, through the air and the fog layer above each: the sun's, the moon's once it is brighter;
    // the sun's scaled outside the sky table
    const float base_y = typed ? sh.shell[0] : sh.altitude, top_y = typed ? sh.shell[1] : sh.altitude + sh.thickness;
    const Atmosphere over_rain = f.weather ? air_over_rain(air, stepped) : air;
    const auto light_at = [&](Vec3 dir, float e, float y) { const Vec3 t = transmittance_towards(over_rain, y, dir); return Vec3{t.x * e, t.y * e, t.z * e}; };
    const Vec3 sun_top = light_at(f.sun, e_sun * sun_scale, top_y), moon_top = light_at(f.moon, e_moon, top_y);
    const bool moonlit = luminance(moon_top) > luminance(sun_top);
    const Vec3 cloud_body = moonlit ? f.moon : f.sun, top = moonlit ? moon_top : sun_top, base = light_at(cloud_body, moonlit ? e_moon : e_sun * sun_scale, base_y);
    stats_.cloud_moonlit = sh.volumetric && moonlit;
    sh.sun_direction[0] = cloud_body.x; sh.sun_direction[1] = cloud_body.y; sh.sun_direction[2] = cloud_body.z;
    sh.sun_irradiance[0] = base.x; sh.sun_irradiance[1] = base.y; sh.sun_irradiance[2] = base.z;
    sh.sun_top[0] = top.x; sh.sun_top[1] = top.y; sh.sun_top[2] = top.z;
    const float zenith_scale = static_cast<float>(kPi) * display * 0.9f;
    sh.ambient_top[0] = cloud_zenith_.x * zenith_scale; sh.ambient_top[1] = cloud_zenith_.y * zenith_scale; sh.ambient_top[2] = cloud_zenith_.z * zenith_scale;
    // the bounce of the body that lights the clouds: off the ground, or over a fog layer off its top and the ground through it, read above it
    const double layer_depth = moonlit ? d_moon : d_sun;
    const float through = layered ? static_cast<float>(std::exp(-layer_left(layer_depth, 2, static_cast<double>(layer_height)))) : 1.0f;
    // delta-Eddington at the aerosol's phase: the peak g^2 passes as direct light, the rest scatters 1/2 - 3/4 g' mu up and the remainder down
    const float g = static_cast<float>(air.mie_g), w0 = static_cast<float>(air.fog_layer_albedo), forward_peak = g * g;
    const float up_share = 0.5f - 0.75f * (g / (1.0f + g)) * std::max(cloud_body.y, 0.0f);
    const float direct = layered ? std::pow(through, 1.0f - w0 * forward_peak) : 1.0f;
    const float scattered = layered ? (1.0f - forward_peak) * w0 / (1.0f - w0 * forward_peak) * (1.0f - direct) : 0.0f;
    const float fog_reflect = scattered * up_share, ground_in = (direct + scattered * (1.0f - up_share)) * direct;
    const auto air_light = [&](Vec3 dir, float e) { const Vec3 t = layered ? air_transmittance_towards(over_rain, 2, dir) : transmittance_towards(over_rain, 2, dir); return Vec3{t.x * e, t.y * e, t.z * e}; };
    const Vec3 lit = air_light(cloud_body, moonlit ? e_moon : e_sun);
    const float lit_scale = moonlit ? 1.0f : sun_scale;
    const float bounce = std::max(cloud_body.y, 0.0f) * 0.5f;
    sh.ambient_low[0] = f.haze.x * 0.7f + (sky.ground_albedo.r * ground_in + fog_reflect) * lit.x * lit_scale * bounce;
    sh.ambient_low[1] = f.haze.y * 0.7f + (sky.ground_albedo.g * ground_in + fog_reflect) * lit.y * lit_scale * bounce;
    sh.ambient_low[2] = f.haze.z * 0.7f + (sky.ground_albedo.b * ground_in + fog_reflect) * lit.z * lit_scale * bounce;
    if (sh.cloud_field) {
        // the field form's light as it was: the sun's alone from 2 m up through the fog layer over the base, the table's zenith
        const Vec3 through_air = transmittance_towards(over_rain, 2, f.sun), sun = lifted(through_air, d_sun, 2, static_cast<double>(sh.altitude), e_sun * sun_scale);
        const Vec3 on_ground{through_air.x * e_sun, through_air.y * e_sun, through_air.z * e_sun};
        sh.sun_direction[0] = f.sun.x; sh.sun_direction[1] = f.sun.y; sh.sun_direction[2] = f.sun.z;
        sh.sun_irradiance[0] = sh.sun_top[0] = sun.x; sh.sun_irradiance[1] = sh.sun_top[1] = sun.y; sh.sun_irradiance[2] = sh.sun_top[2] = sun.z;
        const float up = std::max(f.sun.y, 0.0f) * 0.5f * sun_scale;
        sh.ambient_low[0] = f.haze.x * 0.7f + sky.ground_albedo.r * on_ground.x * up;
        sh.ambient_low[1] = f.haze.y * 0.7f + sky.ground_albedo.g * on_ground.y * up;
        sh.ambient_low[2] = f.haze.z * 0.7f + sky.ground_albedo.b * on_ground.z * up;
        sh.ambient_top[0] = shown.zenith.x * 0.9f; sh.ambient_top[1] = shown.zenith.y * 0.9f; sh.ambient_top[2] = shown.zenith.z * 0.9f;
        stats_.cloud_moonlit = false;
    }
    fx.clouds->active = sh.volumetric && shown_effects.clouds && !surfaces_only;
    map_showers(r, fx.clouds->active ? 1.0f - sh.cloud_fade : 1.0f);
    fx.shadows->active = sh.shadow_size != 0 && shown_effects.clouds;
    if (sh.volumetric && !shown_effects.clouds && viewer.valid) fx.clouds->ask(r, r.forward_samples(settings, viewer.camera), r.temporal_method(settings));
    if (sh.shadow_size == 0) fx.clouds->drop_shadow();
    if (!sh.deck_on) fx.clouds->drop_deck();
    if (!sh.volumetric && !sh.layer) drop_clouds(r, fx, f.weather ? tier : CloudTier::Off);
    else if (sh.cloud_field) {
        if (tier == CloudTier::Layer) fx.clouds->drop(CloudTier::Layer);
        drop_map(r);
        drop_means(r);
    } else if (!sh.volumetric && !waits) {
        fx.clouds->drop(CloudTier::Layer);
        drop_means(r);
    }
    stats_.layer_clouds = sh.layer && shown_effects.clouds;
    stats_.volumetric_clouds = sh.volumetric && shown_effects.clouds;
    stats_.cloud_fade = sh.cloud_fade;

    // the sun owns one directional light: the moon's when the sun's light has gone
    o.light = true;
    o.sun_entity = sky.sun.id;
    Vec3 sun_light = f.sun_color, moon_light = f.moon_color;
    if (layered) {
        Atmosphere clear = air;
        clear.fog_layer = 0;
        const auto above_layer = [&](Vec3 dir, float lux) {
            const Vec3 t = transmittance_towards(clear, 2, dir);
            const float scale = lux * display * f.resolved.lighting;
            return Vec3{t.x * scale, t.y * scale, t.z * scale};
        };
        sun_light = above_layer(f.sun, sky.sun_illuminance);
        moon_light = above_layer(f.moon, moon_lux);
    }
    const bool moon = luminance(moon_light) > luminance(sun_light);
    const Vec3 body = moon ? f.moon : f.sun, col = moon ? moon_light : sun_light;
    const float peak = std::max({col.x, col.y, col.z});
    o.light_direction[0] = -body.x; o.light_direction[1] = -body.y; o.light_direction[2] = -body.z;
    if (peak > 1e-12f) { o.light_color[0] = col.x / peak; o.light_color[1] = col.y / peak; o.light_color[2] = col.z / peak; o.light_intensity = peak; }
    else { o.light_color[0] = o.light_color[1] = o.light_color[2] = 1; o.light_intensity = 0; }
    // the light shafts (manual 38, "Light shafts"): the tier's froxel grid and the light's first order share of the air's in-scatter
    const bool mapped_sky = rn::resolve_water_weather_tier(rn::WaterWeatherTier::Auto, settings) == rn::WaterWeatherTier::Low;
    stats_.shaft_sunlight = 1;
    stats_.shaft_sunlight_pending = false;
    if (weather_fog && settings.light_shafts && quality != rn::WaterWeatherTier::Low && !mapped_sky) {
        const SunShare share = sun_share(*tables, cam_y, body);
        o.fog_shafts = quality == rn::WaterWeatherTier::High ? 2 : 1;
        if (clouds && shown_effects.clouds && !moon && body.y > 0.004f) {
            auto& c = o.shaft_clouds;
            set4(c.cover, sh.coverage, sh.density, static_cast<float>(sh.drift[0] - sh.flat_origin[0]), static_cast<float>(sh.drift[1] - sh.flat_origin[1]));  // the shafts plan in the world
            // the air under and over the clouds parts at the base over the camera, not at the lowest one a summit or a far zone brings down
            CloudShell parts{base_y, top_y};
            if (!sh.cloud_field) {
                const CloudCover here = cloud_cover_at(f.resolved, sh.zones, world_eye.x, world_eye.z);
                CloudShell far{sh.second_plane, sh.second_plane + f.resolved.second_thickness};
                if (typed) {
                    const CloudSky moment = sh.sky_of(f.resolved, {});
                    const float lower = sh.map_types[0] - sh.map_type, higher = sh.map_types[1] - sh.map_type;
                    parts = cloud_open_shell(moment, 0, sh.map_types[0] + here.type_shift, sh.map_types[1] + here.type_shift);
                    parts = {parts.low * here.rise, parts.high * here.rise};
                    if (sh.second) far = cloud_open_shell(moment, 1, f.resolved.second_type + lower, f.resolved.second_type + higher);
                }
                if (sh.second && !(here.coverage > 0.001f)) parts = far;
                else if (sh.second && typed) parts = {std::min(parts.low, far.low), std::max(parts.high, far.high)};
            }
            set4(c.slab, parts.low, parts.high - parts.low, sh.cloud_field ? static_cast<float>(sh.seed) : 0.0f, static_cast<float>(shade.light));
            // without the shadow map (a device that has none, the fade) the volumetric clouds shade the air as the layer over the same cells
            const bool cells = sh.layer || (typed && (sh.shadow_size == 0 || sh.cloud_fade < 1));
            c.open = stats_.shaft_sunlight = mean_sunlight(stepped, body, !cells, live);
            c.beam = static_cast<std::uint16_t>(std::clamp(static_cast<float>(shade.beam), 0.0f, 1.0f) * 65535.0f + 0.5f);
            const RestCurve rest = rest_curve(*tables, body.y, std::max(top_y, cam_y));
            std::copy(std::begin(rest.words), std::end(rest.words), c.rest);
            c.form = static_cast<std::uint16_t>(sh.cloud_field ? (sh.layer ? 3u : sh.cloud_shading == CloudShading::Volume ? 5u : 4u) : cells ? 1u : 2u);
            if (sh.cloud_field) { c.window[0] = sh.skew[0] * sh.thickness; c.window[1] = sh.skew[1] * sh.thickness; }
            const auto named = [&](std::uint64_t id) {
                const std::uint32_t index = id != 0 ? r.texture_index(id) : 0u;
                return index != 0 ? r.device().bindless_alias(index, r::kBindlessGlobalWindow) : 0u;
            };
            if (c.form == 1u) {
                sh.land_block(0, 0, o.shaft_land.land);
                if (o.shaft_land.land[0][2] > 0) o.shaft_land.ground[0] = named(sh.cloud_ground);
            }
            if (c.form == 1u && map_ != 0 && sh.cloud_map != 0) {
                c.window[0] = static_cast<float>(sh.map_corner[0]); c.window[1] = static_cast<float>(sh.map_corner[1]);
                o.shaft_layer_map = named(map_);
                c.slab[2] = static_cast<float>(named(relief_));
            }
        }
        o.fog_sun_share[0] = share.rayleigh; o.fog_sun_share[1] = share.aerosol; o.fog_sun_share[2] = share.g;
    }
    // the mist: from the Medium tier up, on a device that reads the terrain's heights by table index
    bool misty = false;
    if (weather_fog && we != nullptr && quality != rn::WaterWeatherTier::Low && !mapped_sky && !surfaces_only && !r.low_forms(settings) && r.device().capabilities().binding != r::BindingModel::TextureSlots) {
        mist_->sources.clear();
        r.air_sources(world, mist_->sources);
        const bool banks = f.resolved.mist > 0 || std::any_of(sh.zones.begin(), sh.zones.end(), [](const ResolvedZone& z) { return z.weather.mist > 0; });
        misty = (banks && f.resolved.mist_density > 0) || !mist_->sources.empty();
    }
    if (misty) {
        present_mist(*we, f.resolved, seconds, step_hz, quality == rn::WaterWeatherTier::High);
        fx.mist->active = true;
        o.mist_volume = fx.mist->volume(r);
        r.want_terrain_sample();
    }
    // The shader applies the full remaining column at the receiver.
    o.fog_layer[2] = static_cast<float>(moon ? d_moon : d_sun);
    // under a zone's clouds the camera's sun is the share they let through, by the footprint weight the march reads at the camera
    const float lighting = f.weather ? (sh.zone_count > 0 ? zone_cloud_lighting(f.resolved, sh.zones, world_eye.x, world_eye.z) : f.resolved.lighting) : 1.0f;
    if (f.weather && sh.zone_count > 0 && f.resolved.lighting > 0) o.light_intensity *= lighting / f.resolved.lighting;
    if (!moon) {
        o.light_intensity *= sun_scale;
        o.light_color[0] *= regions.sun_tint.r;
        o.light_color[1] *= regions.sun_tint.g;
        o.light_color[2] *= regions.sun_tint.b;
    }
    if (f.sun.y > 0) {
        if (we != nullptr && we->sun_light_scale <= 0) tell_dark_sun(world, "Weather.sun_light_scale");
        else if (sky_ptr != nullptr && sky_ptr->sun_illuminance <= 0) tell_dark_sun(world, "Sky.sun_illuminance");
    }
    // where the shadow map reaches, the lit shaders take the clouds over each point in place of that even dimming; only for the light the clouds take
    if (sh.layer && sh.shadow_size > 0) sh.shadow_deck = layer_deck_light(sh.coverage, sh.density, lighting);
    sh.shadow_undim = sh.shadow_size > 0 && moon == moonlit && lighting > 1e-4f ? 1.0f / lighting : 0.0f;
    // Disc: the clouds before the sun's disc as the camera sees it (manual 38, "The sun's shadow")
    const float view_tan = viewer.camera.orthographic ? viewer.camera.ortho_size : std::tan(std::clamp(viewer.camera.fov, 1.0f, 179.0f) * static_cast<float>(kPi) / 360.0f);
    const rn::PixelRect view_rect = rn::camera_pixel_rect(viewer.camera, settings.width, settings.height);
    const float detail_fade = viewer.valid ? cloud_detail_fade(view_tan, rn::render_scale_size(settings, view_rect.width, view_rect.height)[1], sh.cloud_span) : 0.0f;
    const std::int64_t disc_t0 = platform::monotonic_ns();
    const Vec3 disc_eye{static_cast<float>(world_eye.x), static_cast<float>(world_eye.y), static_cast<float>(world_eye.z)};
    const float disc = f.weather && f.resolved.sun_shadow == SunShadow::Disc && !moon ? sun_disc_transmittance(sh.sky_of(f.resolved, sh.zones), disc_eye, f.sun, sh.volumetric, sh.volumetric ? noise_hold_.get() : nullptr, detail_fade) : 1.0f;
    stats_.sun_disc_us = static_cast<double>(platform::monotonic_ns() - disc_t0) / 1e3;
    o.shadow_strength = f.weather && !moon ? sun_shadow_strength(f.resolved, lighting, disc) * regions.shadow_scale : lighting;
    stats_.sun_disc = disc;

    // the sky as the environment: the material the shader reads, and what the bake keys on
    rn::SkyboxMaterial& m = o.skybox;
    if (m.shader != kSkyShader) { m.name = "weather-sky"; m.shader = kSkyShader; }
    m.textures["_SkyView"] = rn::Renderer::texture_reference(view_texture);
    // the ground's ambient light keeps the whole moon while the sky shows a share of it (manual 38, "The moon apart from its light")
    if (ambient_texture != 0) m.textures["_SkyViewAmbient"] = rn::Renderer::texture_reference(ambient_texture);
    else m.textures.erase("_SkyViewAmbient");
    stats_.table_ambient = ambient_texture != 0;
    // the moon's face once its texture is in the store; until then, and without one, the built-in maria
    const std::string face = sky.moon_face.id != 0 ? r.asset_texture_key(sky.moon_face.id) : std::string();
    if (!face.empty()) m.textures["_MoonFace"] = face;
    else m.textures.erase("_MoonFace");
    stats_.moon_face = !face.empty();
    auto vec = [&](const char* key, float x, float y, float z, float w) { m.colors[key] = {x, y, z, w}; };
    vec("_SunDirection", f.sun.x, f.sun.y, f.sun.z, 1);
    // what follows each view's camera (the discs, the fog layer above it, the night's air): prepare_view, from these terms
    view_.tables = tables;
    view_.sun = f.sun;
    view_.moon = f.moon;
    view_.d_sun = d_sun;
    view_.d_moon = d_moon;
    view_.layer = layered ? air.fog_layer : 0.0;
    view_.layer_height = static_cast<double>(layer_height);
    view_.sun_lux = sky.sun_illuminance;
    view_.moon_lux = moon_lux;
    view_.display = display;
    view_.moon_sky = sky;
    // the stars' twinkle: the nearest 60th of a second, wrapped where a float still counts it exactly
    view_.twinkle = static_cast<float>(jage::core::saturate_cast<long long>(std::round(std::fmod(std::max(f.seconds, 0.0) * 60.0, 16777216.0))) % 16777216);
    view_.milky_way = kMilkyWayCentre * sky.milky_way * static_cast<float>(kPi) * display;
    // the cloud layer's light, also in the bake: the brighter body's at the layer's base, so no camera height reaches what the bake keys on
    const Vec3 layer_sun = light_at(f.sun, e_sun, sh.altitude), layer_moon = light_at(f.moon, e_moon, sh.altitude);
    const bool moon_layer = !sh.cloud_field && luminance(layer_moon) > luminance(layer_sun);
    const Vec3 layer_light = sh.cloud_field ? sun_above : moon_layer ? layer_moon : layer_sun;
    // the air under the layer: its mean extinction, above 0 for the moon's sign; over it: its vertical depth by the clouds' mean sunlight below
    const double layer_up = std::max(1.0, static_cast<double>(sh.altitude)), aerosol = (air.mie_scattering + air.mie_absorption) * air.mie_height, clear = static_cast<double>(air.rayleigh_scattering.y) * air.rayleigh_height;
    const double aerosol_over = std::exp(-layer_up / air.mie_height), clear_over = std::exp(-layer_up / air.rayleigh_height);
    const double air_under = aerosol * (1.0 - aerosol_over) + clear * (1.0 - clear_over), air_over = aerosol * aerosol_over + clear * clear_over;
    const float extinction = std::max(static_cast<float>(air_under / layer_up), 1e-12f);
    vec("_SunIrradiance", layer_light.x, layer_light.y, layer_light.z, moon_layer ? -extinction : extinction);
    moon_terms(phase);
    view_.moon_peak = moon_peak_;
    m.floats["_MoonLit"] = moon_lit_;
    m.floats["_Earthshine"] = moon_earthshine_;
    const bool milky_way = sky.night_sky && settings.sky_night && sky.milky_way > 0 && quality != rn::WaterWeatherTier::Low;
    m.floats["_NightSky"] = sky.night_sky ? 1.0f : 0.0f;
    m.floats["_MilkyWay"] = milky_way ? 1.0f : 0.0f;
    vec("_GroundAlbedo", sky.ground_albedo.r, sky.ground_albedo.g, sky.ground_albedo.b, static_cast<float>(air_over / std::max(static_cast<double>(sh.sunlight), 0.01)));
    vec("_LutSunDirection", shown.reference.x, shown.reference.y, shown.reference.z, shown.horizon);
    const float radius = sky.sun_angular_diameter * static_cast<float>(kPi) / 360.0f;
    // clouds Off: no cirrus and no base layer in the view or in the bake (manual 38, "Switches")
    const bool clouds_off = tier == CloudTier::Off;
    vec("_CloudShape", sh.thickness, f.weather && !clouds_off ? f.resolved.cirrus : 0.0f, kStarZero * sky.star_brightness * display, radius);
    vec("_Cloud", clouds_off ? 0.0f : sh.coverage, clouds_off ? 0.0f : sh.density, static_cast<float>(sh.drift[0] - sh.flat_origin[0]), static_cast<float>(sh.drift[1] - sh.flat_origin[1]));  // _RenderOrigin holds the world's origin
    vec("_MoonDirection", f.moon.x, f.moon.y, f.moon.z, moon_angular_diameter(sky) * static_cast<float>(kPi) / 360.0f);
    // the stars turn with the day about the axis the sun's arc turns about
    Vec3 star_axis;
    if (sky.sun_by_location) {
        const double lat = static_cast<double>(sky.latitude) * kPi / 180, north = static_cast<double>(sky.north_degrees) * kPi / 180;
        star_axis = {static_cast<float>(dm::cos(lat) * dm::sin(north)), static_cast<float>(dm::sin(lat)), static_cast<float>(-dm::cos(lat) * dm::cos(north))};
    } else {
        const double pk = static_cast<double>(sky.sun_peak_elevation) * kPi / 180.0, azr = static_cast<double>(sky.sun_azimuth) * kPi / 180.0;
        const double ax = std::sin(pk) * std::sin(azr), ay = std::cos(pk), az2 = std::sin(pk) * std::cos(azr);
        star_axis = {static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(az2)};
    }
    m.colors["_StarAxis"] = {star_axis.x, star_axis.y, star_axis.z, 0};
    // the Milky Way's texture lives while it draws: made when it turns on or the stars' axis turns, gone when it turns off
    if (!milky_way && milky_way_ != 0) { (void)r.destroy_texture(milky_way_); milky_way_ = 0; m.textures.erase("_MilkyWay"); }
    if (milky_way && milky_way_ == 0) {
        milky_way_ = r.create_texture("weather-milky-way", kMilkyWaySize, kMilkyWaySize, rn::TextureFormat::R8, true, false);
        if (rn::RuntimeTexture* t = r.runtime_texture(milky_way_)) {
            t->sampler.filter = assets::TextureFilter::Bilinear;
            t->sampler.wrap_u = t->sampler.wrap_v = assets::TextureWrap::Clamp;
        }
        milky_way_axis_ = {0, 0, 0};
    }
    if (milky_way && (star_axis.x != milky_way_axis_.x || star_axis.y != milky_way_axis_.y || star_axis.z != milky_way_axis_.z)) {
        if (rn::RuntimeTexture* t = r.runtime_texture(milky_way_)) {
            const std::int64_t t0 = platform::monotonic_ns();
            (void)t->set_pixels(milky_way_texels(star_axis, sun_direction(sky, 12.0)));
            stats_.milky_way_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
            (void)r.apply_texture(milky_way_);
            milky_way_axis_ = star_axis;
        }
    }
    if (milky_way_ != 0) m.textures["_MilkyWay"] = rn::Renderer::texture_reference(milky_way_);
    stats_.milky_way_bytes = milky_way_ != 0 ? kMilkyWaySize * kMilkyWaySize : 0u;
    m.floats["_StarAngle"] = static_cast<float>(std::fmod(f.hours * (sky.sun_by_location && !sky.mirror_east ? -15.0 : 15.0), 360.0));
    const bool under = sh.volumetric && sh.cloud_fade < 1;  // the layer under the volumetric clouds while they fade in
    const float fading = under ? std::max(sh.cloud_fade, 1e-3f) : 0.0f;
    m.floats["_CloudMode"] = sh.layer || under ? 1.0f : 0.0f;
    m.floats["_CloudsOff"] = clouds_off ? 1.0f : 0.0f;
    m.floats["_CirrusVolume"] = sh.volumetric && sh.cirrus_steps > 0 && sh.cirrus_cover > 0 ? 1.0f : 0.0f;
    // the layer's cells from the weather map, its window in the drifted plan (manual 38, "The layer tier")
    if (map_ != 0 && sh.cloud_map != 0) {
        m.textures["_CloudMap"] = rn::Renderer::texture_reference(map_);
        if (relief_ != 0) m.textures["_CloudTile"] = rn::Renderer::texture_reference(relief_);
        else m.textures.erase("_CloudTile");
        // the layer's sky light, half of the zenith's and the haze's as the layer in the sky's map takes it
        vec("_LayerAmbient", shown.zenith.x * 0.45f + f.haze.x * 0.35f, shown.zenith.y * 0.45f + f.haze.y * 0.35f, shown.zenith.z * 0.45f + f.haze.z * 0.35f, 0);
        vec("_CloudWindow", static_cast<float>(sh.map_corner[0]), static_cast<float>(sh.map_corner[1]), fading, 1);
        const core::Vec3d at = r.world_origin_double();
        const rn::RainShowers::Rows rain = sh.showers.rows(at.x, at.y, at.z);
        vec("_RainPlace", rain.place[0], rain.place[1], rain.place[2], rain.place[3]);
        vec("_RainFall", rain.fall[0], rain.fall[1], rain.fall[2], sh.veil_rain());
        vec("_RainFold", rain.fold[0], rain.fold[1], rain.fold[2], rain.fold[3]);
        vec("_RainEven", sh.rain_even, rain.bounds[1], rain.bounds[2], sh.rain_between);
    } else {
        m.textures.erase("_CloudMap");
        m.textures.erase("_CloudTile");
        vec("_CloudWindow", 0, 0, fading, sh.cloud_field ? 2.0f : 0.0f);
    }
    // the land under the layer and the second layer (manual 38); the volumetric tier's march has them of its own
    float land[7][4] = {};
    if (!clouds_off && !sh.cloud_field && f.weather && (sh.layer || under)) sh.land_block(0, 0, land);
    constexpr const char* kLand[7] = {"_CloudLand0", "_CloudLand1", "_CloudLand2", "_CloudLand3", "_CloudLand4", "_CloudLand5", "_CloudLand6"};
    for (std::size_t i = 0; i < 7; ++i) vec(kLand[i], land[i][0], land[i][1], land[i][2], land[i][3]);
    if (sh.cloud_ground != 0 && land[4][3] > 0) m.textures["_CloudGround"] = rn::Renderer::texture_reference(sh.cloud_ground);
    else m.textures.erase("_CloudGround");
    m.floats["_Seed"] = static_cast<float>(sh.seed);
    o.sky = true;
    o.sky_clouds = shown_effects.clouds && !clouds_off && (sh.layer || under || fx.clouds->active || (f.weather && f.resolved.cirrus > 0));
    // the bake follows the shown table's key and the weather's stairs, not the drift or the gusts
    const float shape_in[] = {stepped.cloud_coverage, stepped.cloud_density, stepped.cirrus, stepped.cloud_altitude, stepped.cloud_thickness, static_cast<float>(stepped.seed),
                              sh.layer ? 1.0f : 0.0f, sky.star_brightness, sky.sun_angular_diameter, clouds_off ? 1.0f : 0.0f, sh.cloud_field ? 1.0f : 0.0f, moon_layer ? 1.0f : 0.0f,
                              stepped.cloud_spread, stepped.cloud_terrain, stepped.cloud_peaks, static_cast<float>(stepped.cloud_altitude_above),
                              stepped.second_coverage, stepped.second_density, stepped.second_altitude, stepped.second_thickness, stepped.second_type};
    if (!waiting_for_cpu) {
        sky_shape_key_ = hash_floats(shape_in, std::size(shape_in), shown.bake_key);
        // a new map moves the layer's cells: the bake follows the map shown
        if (map_ != 0) sky_shape_key_ = core::xxh64(&stats_.cloud_map_hash, sizeof stats_.cloud_map_hash, sky_shape_key_);
        if (sh.ground != nullptr) {
            // a turning wind makes a new map every quarter of a m/s: the bake of live frames follows it in steps of 2 m/s and 11 degrees
            const std::uint64_t coarse[3] = {sh.ground->ground->key, static_cast<std::uint64_t>(sh.ground->turn / 16), static_cast<std::uint64_t>(sh.ground->pace / 8)};
            sky_shape_key_ = r.whole_frames() ? core::xxh64(&sh.ground->hash, sizeof sh.ground->hash, sky_shape_key_) : core::xxh64(coarse, sizeof coarse, sky_shape_key_);
        }
    }
    o.sky_key = sky_shape_key_;
    sh.deck_shown = false;
    if (sh.deck_on) {
        // the bake reads the deck drawn for this sky, the camera's step and what else the march reads, the first drawn whole ahead of the first bake
        // its height is the bake's own altitude step, so a climb starts no bake beside its; the zones' cover at the camera in sixteenths of its light
        const double drawn[] = {static_cast<double>(shown.bake_altitude), static_cast<double>(sh.cloud_steps), static_cast<double>(sh.alto_steps), static_cast<double>(sh.cirrus_steps), sh.far_deck ? 1.0 : 0.0,
                                sh.cloud_detail ? 1.0 : 0.0, sh.cloud_near ? 1.0 : 0.0, sh.cloud_reference ? 1.0 : 0.0, static_cast<double>(sh.cloud_shading), static_cast<double>(sh.cloud_light),
                                std::round(static_cast<double>(lighting) * 16.0)};
        const std::uint64_t seen = core::xxh64(drawn, sizeof drawn, o.sky_key);
        // a new deck is drawn from the camera's place; the camera's way alone asks for one once it is kDeckReach from that place
        const double ex = world_eye.x, ez = world_eye.z;
        if (sh.still_resets != deck_resets_ || fx.clouds->deck_key() == 0 || seen != deck_seen_ || std::hypot(ex - sh.deck_spot[0], ez - sh.deck_spot[2]) > kDeckReach) {
            sh.deck_spot[0] = std::round(ex / kDeckStep) * kDeckStep;
            sh.deck_spot[2] = std::round(ez / kDeckStep) * kDeckStep;
        }
        sh.deck_spot[1] = static_cast<double>(shown.bake_altitude);
        deck_seen_ = seen;
        deck_resets_ = sh.still_resets;
        sh.deck_key = core::xxh64(sh.deck_spot, sizeof sh.deck_spot, seen) | 1u;
        fx.clouds->advance_deck(r);
        if (fx.clouds->deck_key() != 0) {
            o.sky_key = fx.clouds->deck_key();
            o.sky_fade_frames = std::max(o.sky_fade_frames, fx.clouds->deck_fade());
            unsettled_ = unsettled_ || o.sky_key != sh.deck_key;
            sh.deck_shown = true;
            r.set_sky_deck({fx.clouds->deck(), f.display / display_scale(fx.clouds->deck_ev100())});
        }
    }
    stats_.sky = true;
    if (stats_.sky_key != o.sky_key) sky_interval_ = o.sky_fade_frames;
    o.sky_fade_frames = sky_interval_;
    stats_.sky_key = o.sky_key;
    stats_.sun_direction[0] = f.sun.x; stats_.sun_direction[1] = f.sun.y; stats_.sun_direction[2] = f.sun.z;
    stats_.lut_sun_direction[0] = shown.reference.x; stats_.lut_sun_direction[1] = shown.reference.y; stats_.lut_sun_direction[2] = shown.reference.z;
}

void SkySource::air_sources(ecs::World& world, std::vector<rn::AirSource>& out) const {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<MistSource>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const MistSource> sources = v.get_read<MistSource>();
        const std::span<const scene::Transform> transforms = v.get_read<scene::Transform>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row)) continue;
            scene::Mat4 m = scene::Mat4::trs(transforms[row].position, transforms[row].rotation, {1, 1, 1});
            if (ecs::parent_of(world, v.entities()[row]).valid()) m = scene::world_of(world, v.entities()[row]);
            const MistSource& s = sources[row];
            // along the entity's axes, whatever its scale
            float way[3] = {0, 0, 0};
            const float own[3] = {s.velocity.x, s.velocity.y, s.velocity.z};
            for (int c = 0; c < 3; ++c) {
                const float* axis = m.m + c * 4;
                const float l = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
                for (int k = 0; k < 3 && l > 0; ++k) way[k] += axis[k] / l * own[c];
            }
            out.push_back({m.m[12], m.m[13], m.m[14], s.radius, s.amount, {way[0], way[1], way[2]}, s.life});
        }
    }
}

void SkySource::present_mist(const Weather& set, const ResolvedWeather& w, double seconds, std::uint32_t hz, bool high) {
    const Shared& sh = *shared_;
    detail::MistFrame& m = *mist_;
    m.on = true;
    m.strength = w.mist; m.density = std::max(w.mist_density, 1e-4f); m.height = w.mist_height; m.start = w.mist_start; m.gather = w.mist_gather; m.softness = w.mist_softness; m.patches = w.mist_patches; m.patch_size = w.mist_patch_size;
    m.seed = w.seed;
    m.steps = high ? 96 : 64;
    m.pace = high ? 0.1f : 0.15f; m.layer_step = high ? 0.16f : 0.2f;
    m.froxels[0] = high ? 160 : 80; m.froxels[1] = high ? 90 : 45;
    m.seconds = seconds;
    const std::array<double, 2> path = wind_path(set, seconds, hz);
    const auto winds = [](const Weather& s) { return std::tuple(s.preset, s.target, s.wind_speed, s.wind_direction, s.transition_seconds, s.transition_start); };
    if (seconds < mist_seconds_) { mist_wind_.reset(); mist_ahead_[0] = mist_ahead_[1] = 0; }  // the clock began anew
    mist_seconds_ = seconds;
    if (mist_wind_ && winds(*mist_wind_) != winds(set)) {
        const std::array<double, 2> before = wind_path(*mist_wind_, seconds, hz);
        for (std::size_t k = 0; k < 2; ++k) mist_ahead_[k] += before[k] - path[k];
    }
    mist_wind_ = set;
    for (std::size_t k = 0; k < 2; ++k) m.wind_path[k] = path[k] + mist_ahead_[k];
    const Vec3 wind = wind_vector(w.wind_speed, w.wind_direction);
    m.wind[0] = wind.x; m.wind[1] = wind.z;
    for (int k = 0; k < 3; ++k) {
        m.sun_direction[k] = sh.sun_direction[k];
        m.sun_irradiance[k] = sh.sun_irradiance[k] * w.lighting;
        m.ambient_top[k] = sh.ambient_top[k]; m.ambient_low[k] = sh.ambient_low[k];
        m.sky_sun[k] = sh.sky_sun[k];
    }
    m.sky_horizon = sh.sky_horizon;
    m.sky_view = sh.sky_view;
    std::copy(std::begin(sh.air), std::end(sh.air), m.air);
    std::copy(std::begin(sh.air_heights), std::end(sh.air_heights), m.air_heights);
    std::copy(std::begin(sh.fog_layer), std::end(sh.fog_layer), m.fog_layer);
    m.table_ev100 = sh.table_ev100;
    m.ev100 = sh.cloud_ev100;
    m.resets = sh.cloud_resets;
    m.zone_count = sh.zone_count;
    m.zone_fog_base = sh.zone_fog_base;
    m.zones = sh.zone_records;
    for (std::uint32_t i = 0; i < sh.zone_count; ++i) m.zone_mist[i] = {sh.zones[i].weather.mist, sh.zones[i].weather.mist_patches, std::max(sh.zones[i].weather.mist_patch_size, 1.0f), 0};
}

void SkySource::prepare_view(rn::Renderer& r, const rn::ExtractedCamera& camera) {
    rn::FrameOverride& o = r.frame_override();
    if (!o.active || !o.sky || !view_.tables) return;
    rn::SkyboxMaterial& m = o.skybox;
    const ViewTerms& v = view_;
    // this view's camera: the layer's clouds hang in the world, so their parallax follows it; the camera is relative to the render origin
    const std::array<float, 4> cam{camera.world.m[12], camera.world.m[13], camera.world.m[14], shared_->altitude};
    m.colors["_Camera"] = cam;
    const core::Vec3d wo = r.world_origin_double();
    m.colors["_RenderOrigin"] = {static_cast<float>(wo.x), static_cast<float>(wo.y), static_cast<float>(wo.z), 0};
    // the discs through the air above this camera, the fog layer taken out (the shader's _FogLayer applies it)
    const double eye_y = std::max(0.0, camera.valid ? static_cast<double>(camera.world.m[13]) + wo.y : 2.0);
    const auto disc_through = [&](Vec3 body, double depth, float illuminance) {
        return lifted_through(transmittance_towards(*v.tables, static_cast<float>(eye_y), body), depth, std::max(1.0, eye_y), std::numeric_limits<double>::infinity(), illuminance * v.display * kSkyDiscScale, v.layer_height);
    };
    // a moon whose centre stands under the horizon while its upper limb is over it: the air towards the middle of what shows
    const auto shown_part = [&](Vec3 body, double radius) {
        const double planet = v.tables->atmosphere.planet_radius, horizon = -dm::acos(std::clamp(planet / (planet + std::max(1.0, eye_y)), -1.0, 1.0));
        const double elevation = dm::asin(std::clamp(static_cast<double>(body.y), -1.0, 1.0)), flat = std::hypot(static_cast<double>(body.x), static_cast<double>(body.z));
        if (elevation - radius >= horizon || elevation + radius <= horizon || !(flat > 1e-6)) return body;
        const double middle = 0.5 * (horizon + elevation + radius), k = dm::cos(middle) / flat;
        return Vec3{static_cast<float>(static_cast<double>(body.x) * k), static_cast<float>(dm::sin(middle)), static_cast<float>(static_cast<double>(body.z) * k)};
    };
    const Vec3 moon_towards = shown_part(v.moon, static_cast<double>(moon_angular_diameter(v.moon_sky)) * kPi / 360.0);
    // the fog layer's depth towards that middle too: towards a centre on the horizon it has no end, towards one under it none at all
    const double d_moon = v.layer > 0 && moon_towards.y != v.moon.y ? v.layer * fog_layer_column(v.tables->atmosphere, 0, moon_towards) : v.d_moon;
    const Vec3 sun_disc = disc_through(v.sun, v.d_sun, v.sun_lux), moon_disc = disc_through(moon_towards, d_moon, v.moon_lux);
    m.colors["_SunDisc"] = {sun_disc.x, sun_disc.y, sun_disc.z, v.twinkle};
    // the disc's luminance apart from its light: its brightest point and channel in multiples of this camera's own white, at the EV it renders at
    const float white = display_scale(r.view_ev100()) / v.display;
    const float peak = moon_disc_luminance(std::max({moon_disc.x, moon_disc.y, moon_disc.z}), moon_angular_diameter(v.moon_sky), v.moon_peak) * static_cast<float>(kPi) * white;
    const float disc_scale = moon_disc_scale(v.moon_sky, peak);
    m.colors["_MoonIrradiance"] = {moon_disc.x * disc_scale, moon_disc.y * disc_scale, moon_disc.z * disc_scale, 0};
    m.colors["_FogLayer"] = {static_cast<float>(layer_left(v.d_sun, eye_y, v.layer_height)), static_cast<float>(layer_left(d_moon, eye_y, v.layer_height)), 0, 0};
    const double above = v.layer > 0 ? v.layer * v.layer_height * std::exp(-eye_y / v.layer_height) : 0.0;
    m.colors["_FogLayerView"] = {static_cast<float>(above), 0, 0, 0};
    // the night sky: the zenith's optical depth above the camera without the fog layer (the shader's), the Milky Way's centre
    const Vec3 zenith_t = transmittance_towards(*v.tables, static_cast<float>(eye_y), Vec3{0, 1, 0});
    const auto depth = [&](float t) { return static_cast<float>(std::clamp(-std::log(std::max(static_cast<double>(t), 1e-6)) - above, 0.0, 13.8155)); };
    m.colors["_Night"] = {depth(zenith_t.x), depth(zenith_t.y), depth(zenith_t.z), v.milky_way};
}

std::mutex g_sources_mutex;
std::unordered_map<const rn::Renderer*, std::unique_ptr<SkySource>> g_sources;

}  // namespace

void zone_record(const ResolvedZone& z, float sea, float out[kZoneRecordFloats]) {
    const bool sphere = z.shape == ZoneShape::Sphere;
    const float f[kZoneRecordFloats] = {
        z.centre.x, z.centre.y, z.centre.z, sphere ? 1.0f : 0.0f,
        z.axis_x.x, z.axis_x.y, z.axis_x.z, sphere ? z.radius : z.half.x,
        z.axis_z.x, z.axis_z.y, z.axis_z.z, z.half.z,
        z.half.y, z.blend, sea, z.weather.fog_layer_density,
        fog_medium(z.weather), z.weather.cloud_coverage, z.weather.cloud_density, z.weather.rain,
        z.weather.cloud_type, z.weather.cloud_altitude, z.weather.cloud_terrain, z.weather.cloud_peaks};
    std::memcpy(out, f, sizeof f);
}

std::vector<std::size_t> zones_in_reach_world(std::span<const ResolvedZone> zones, const schema::Vec3d& at, double reach, std::size_t limit, std::size_t* reached) {
    std::vector<std::size_t> order;
    std::vector<double> d(zones.size());
    for (std::size_t i = 0; i < zones.size(); ++i) {
        d[i] = zone_distance(zones[i], at.x, at.y, at.z);
        if (d[i] <= reach) order.push_back(i);
    }
    if (reached != nullptr) *reached = order.size();
    if (order.size() > limit) {
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return d[a] < d[b]; });
        order.resize(limit);
        std::sort(order.begin(), order.end());
    }
    return order;
}

std::vector<std::size_t> zones_in_reach(std::span<const ResolvedZone> zones, Vec3 at, double reach, std::size_t limit, std::size_t* reached) {
    return zones_in_reach_world(zones, {static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z)}, reach, limit, reached);
}

void attach_renderer(rn::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    if (g_sources.contains(&r)) return;
    auto source = std::make_unique<SkySource>(r);
    r.add_procedural_source(source.get());
    g_sources[&r] = std::move(source);
}

void detach_renderer(rn::Renderer& r) {
    std::unique_ptr<SkySource> gone;
    {
        const std::lock_guard<std::mutex> lock(g_sources_mutex);
        const auto it = g_sources.find(&r);
        if (it == g_sources.end()) return;
        gone = std::move(it->second);
        g_sources.erase(it);
    }
    r.remove_procedural_source(gone.get());
}

RenderStats render_stats(const rn::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it == g_sources.end() ? RenderStats{} : it->second->stats();
}

std::vector<RainImpact> rain_impacts(const rn::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it == g_sources.end() ? std::vector<RainImpact>{} : it->second->impacts();
}

void register_rain_water(RainWaterQuery query) noexcept { g_rain_water.store(query, std::memory_order_release); }

void set_cloud_debug(rn::Renderer& r, CloudDebug mode) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_debug(mode);
}
void set_cloud_spans(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_spans(on);
}
void empty_cloud_tiles(rn::Renderer& r, double x, double z, double metres) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->empty_cloud_tiles(x, z, metres);
}

void set_cloud_full_resolution(rn::Renderer& r, bool full) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_full_resolution(full);
}

void set_cloud_noise_directory(std::string_view directory) {
    NoiseStore& s = noise_store();
    const std::lock_guard<std::mutex> lock(s.m);
    s.directory = directory;
}
void hold_cloud_noise(bool held) {
    NoiseStore& s = noise_store();
    const std::lock_guard<std::mutex> lock(s.m);
    s.holding = held;
}
void set_cloud_whole_form(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_whole_form(on);
}

void set_cloud_march_groups(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_march_groups(on);
}

void set_cloud_reference(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_cloud_reference(on);
}

void set_fog(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_fog(on);
}

void reset_cloud_history(rn::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->reset_cloud_history();
}

bool cpu_sky_table(const rn::Renderer& r, std::vector<float>& rgb, bool air) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->cpu_reference(rgb, air);
}

bool read_sky_table(const rn::Renderer& r, std::vector<float>& rgb, std::uint32_t& width, std::uint32_t& height, bool air) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->table(rgb, width, height, air);
}

namespace {
// every renderer draws the sky and the weather once it is ready (the jage executable and players link this object whole)
void extension(rn::Renderer& r, bool attach) {
    if (attach) attach_renderer(r);
    else detach_renderer(r);
}
// the shader census: the clouds' and the rain's stages and pipelines across tier samples
void census(rn::Renderer& r) {
    for (const WeatherStage& s : kCloudStages) r.queue_census_shader(request(r.device(), s.file, s.entry, s.stage));
    const WeatherStage march = march_stage(r.device());
    r.queue_census_shader(request(r.device(), march.file, march.entry, march.stage));
    for (const CloudMarchForm& m : kMarchForms) {
        r.queue_census_shader(request(r.device(), march.file, march.entry, march.stage, m.defines));
        r.queue_census_shader(request(r.device(), "clouds.slang", "fsShadowMap", shaders::Stage::Fragment, m.defines));
    }
    for (const WeatherStage& s : kRainStages) {
        const WeatherStage& draw = &s == &kRainStages[0] && share_drop_light(r.device()) ? kDrawDrops : s;
        r.queue_census_shader(request(r.device(), draw.file, draw.entry, draw.stage));
    }
    if (share_drop_light(r.device())) {
        for (const WeatherStage& s : {kFindDrops, kLightDrops, kOrderDrops, kRainTriangle, kRainDepth}) r.queue_census_shader(request(r.device(), s.file, s.entry, s.stage));
        for (const WeatherStage& s : kSheetForms) r.queue_census_shader(request(r.device(), s.file, s.entry, s.stage));
    }
    r.queue_census_shader(request(r.device(), kSplashStage.file, kSplashStage.entry, kSplashStage.stage));
    r.census_queued_decals();  // where the impacts leave decals
    const std::vector<shaders::CompileRequest> mist = detail::mist_stages(r.device());
    for (const shaders::CompileRequest& s : mist) r.queue_census_shader(s);
    if (rn::temporal_capable(r.device().capabilities())) {
        r.queue_census_shader(request(r.device(), kCloudMotionStage.file, kCloudMotionStage.entry, kCloudMotionStage.stage));
    }
    r.flush_census_shaders();
    std::vector<std::uint8_t> samples(r.census_samples().begin(), r.census_samples().end());
    if (samples.empty()) samples.push_back(1u);
    auto shared = std::make_shared<Shared>();
    CloudFeature clouds(shared);
    RainFeature rain(shared);
    const std::unique_ptr<detail::MistDraw> banks = detail::make_mist_feature(std::make_shared<detail::MistFrame>());
    for (const std::uint8_t s : samples) {
        clouds.warm(r.device(), s);
        if (!mist.empty()) banks->warm(r.device(), s);
    }
    clouds.warm_forms(r.device());
    clouds.warm_layer_shadow(r.device());
    rain.warm(r.device());
    if (rn::temporal_capable(r.device().capabilities())) {
        clouds.warm(r.device(), 1, true);
    }
}
void snow_census(rn::Renderer& r) { r.census_lying_snow(); }
void wet_census(rn::Renderer& r) { r.census_wet_surfaces(); }
[[maybe_unused]] const bool g_extension = (rn::register_renderer_extension(&extension), rn::register_shader_census(&census, {"Sky", "Weather", "WeatherZone", "EnvironmentRegion", "MistSource"}),
                                                rn::register_form_census(&snow_census, {rn::kLyingSnowSet}), rn::register_form_census(&wet_census, {rn::kWetnessSet}), true);
void component_tier_state(const rn::QualityRequest&, const rn::QualityResolution&, rn::QualityState& s) {
    s.state = "auto";
    s.source = rn::QualitySource::Component;
    s.reason = "per Weather entity; auto takes the profile's water and weather tier";
}
void cloud_state(const rn::QualityRequest&, const rn::QualityResolution& r, rn::QualityState& s) {
    s.state = "auto";
    s.source = rn::QualitySource::Component;
    s.reason = std::string("per Weather entity; auto is the layer at the low tier, the march elsewhere (profile tier ") + std::string(rn::water_weather_tier_name(r.settings.water_weather_tier)) + ")";
}
template <typename F> bool each_weather(ecs::World& w, F f) {
    bool any = false;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<Weather>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) for (Weather& x : v.get<Weather>()) { f(x); any = true; }
    return any;
}
bool weather_tier_off(ecs::World& w, const rn::RenderSettings& s) {
    bool changed = false;
    (void)each_weather(w, [&](Weather& x) { if (rn::resolve_water_weather_tier(static_cast<rn::WaterWeatherTier>(x.tier), s) != rn::WaterWeatherTier::Low) { x.tier = WaterWeatherTier::Low; changed = true; } });
    return changed;
}
bool clouds_off(ecs::World& w, const rn::RenderSettings& s) {
    bool changed = false;
    (void)each_weather(w, [&](Weather& x) {
        const bool layer = x.cloud_tier == CloudTier::Layer || (x.cloud_tier == CloudTier::Auto && rn::resolve_water_weather_tier(static_cast<rn::WaterWeatherTier>(x.tier), s) == rn::WaterWeatherTier::Low);
        if (!layer) { x.cloud_tier = CloudTier::Layer; changed = true; }
    });
    return changed;
}
}  // namespace

JAGE_RENDER_FEATURE_KEY(.key = "weather.tier", .subsystem = "weather", .binding = "Weather.tier over the profile's water_weather_tier", .states = "low|medium|high|auto",
                        .off = "low", .sw = rn::SwitchKind::Component, .cost = rn::CostClass::PerPixel, .status = rn::OffStatus::Coherent,
                        .off_image = "the low tier: the cloud layer and the quarter-resolution march", .evidence = "weather.render.tiers, weather.render.cloud_tiers",
                        .cost_note = "manual 38 \"Measured cost\"", .state = &component_tier_state, .set_off = &weather_tier_off, .off_changes_sky = true);
JAGE_RENDER_FEATURE_KEY(.key = "weather.clouds", .subsystem = "weather", .binding = "Weather.cloud_tier; off: no clouds, no cirrus and no bake layer", .states = "off|layer|volumetric|auto", .off = "layer",
                        .sw = rn::SwitchKind::Component, .cost = rn::CostClass::PerPixel, .status = rn::OffStatus::Coherent,
                        .off_image = "the cloud layer in place of the march: the weather map's cells, no volume", .evidence = "weather.render.cloud_tiers the_tier_picks_the_clouds_and_their_resolution; weather.render.cloud_switch",
                        .cost_note = "manual 38 \"Measured cost\"", .state = &cloud_state, .set_off = &clouds_off, .off_changes_sky = true);

}  // namespace jage::weather
