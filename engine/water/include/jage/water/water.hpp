#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/geo.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/weather/weather.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Water and ocean (manual 37): the FFT ocean's sea state and its deterministic CPU sampler, shared by the GPU renderer, buoyancy and
// effects; lakes and rivers; buoyancy as a fixed-phase force applied in the physics step.
namespace jage::water {

using schema::Color;
using schema::Vec2;
using schema::Vec3;

enum class OceanPreset : std::uint8_t { Calm = 0, Tropical = 1, Moonlit = 2, Swell = 3, Storm = 4, Hurricane = 5, Custom = 6 };
enum class WeatherLink : std::uint8_t { Follow = 0, Manual = 1 };
enum class OceanTier : std::uint8_t { Auto = 0, Low = 1, Medium = 2, High = 3 };
struct WaterExposureTag { static constexpr std::string_view name = "texture"; };

// The ocean: one entity (the lowest id wins), its Transform's y the sea level; seed to sampler_modes are the simulation's, the rest is
// look. With `weather` Follow a Weather's wind owns the sea state's wind half; seed, depth and tiles stay authored.
struct Ocean {
    OceanPreset preset = OceanPreset::Swell;
    std::uint32_t seed = 1234;
    float wind_speed = 11;             // m/s (Custom)
    float wind_direction = 30;         // degrees the wind blows towards: 0 along +z, 90 along +x
    float fetch_km = 550;              // (Custom)
    float depth = 100;                 // m: the dispersion's water depth
    float swell = 0.8f;                // 0 to 2: aligns the long waves (Custom)
    float spread = 0.2f;               // 0 directional to 1 isotropic (Custom)
    float detail = 1;                  // 0 to 1: keeps the short waves (Custom)
    float choppiness = 1;              // 0 to 2: horizontal displacement (Custom)
    Vec3 tiles{512, 96, 18};           // m, the three cascades' tile lengths, largest first
    std::uint32_t sampler_modes = 1024; // the modes of the two large cascades the CPU sampler sums and the GPU displaces by
    WeatherLink weather = WeatherLink::Follow;
    // look
    Color deep_color{0.006f, 0.035f, 0.06f, 1};
    Color scatter_color{0.02f, 0.16f, 0.15f, 1};
    float foam = 1;                    // 0 to 2
    float roughness = 0.08f;
    float clarity = 8;                 // m of visibility through the water
    OceanTier tier = OceanTier::Auto;
    float render_distance = 12000;     // m to the far edge of the surface
    // shore surf (manual 37, "Shore surf"): waves running up the beach; surf_height 0 draws today's shore
    float surf_height = 0;             // m of the breaking wave
    float surf_wavelength = 24;        // m between crests offshore of the band
    float surf_speed = 6;              // m/s of the crests offshore of the band
    float surf_band = 16;              // m of the breaking band seaward of the still-water line
    float surf_reach = 8;              // m up the beach the longest swash runs
    float surf_foam = 1;               // gain on the band's and the swash's foam
    float surf_variation = 0.5f;       // 0 to 1: how much height and arrival vary from wave to wave
    float surf_breakup = 0.5f;         // 0 to 1: how far the foam breaks up along the crests and into patches
    float surf_channels = 1;           // 0 to 1: how far the sheet drains back in channels, each wave at its own pace
    float surf_drying = 5;             // s the wet sand dries in; 0: by the period
    // under water (manual 37, "Underwater"), 0 to 1 each
    float caustics = 0;                // the light the waves focus on the ground, seen from above and below; 0 none
    float shafts = 0.5f;               // shafts of sunlight around a camera in the water, at full surface detail
    float underwater_distortion = 0.3f; // how far the picture of a camera in the water sways
    // how much of the swell reaches a place (manual 37, "Surf exposure"): a texture's red over a world rectangle, 0 none to 1 all
    schema::AssetRef<WaterExposureTag> surf_exposure{};
    Vec2 surf_exposure_min{0, 0};      // m, the rectangle's least world x and z
    Vec2 surf_exposure_max{0, 0};      // m, its greatest
};

// A water surface that is not the ocean: a lake (the top face of a box) or a river (the ribbon of a SplineSweep on the same entity,
// flowing along the curve); a river's flow is UV-space: the material advects along V, the sweep's metres downstream.
enum class WaterKind : std::uint8_t { Lake = 0, River = 1 };
struct WaterFlowTag { static constexpr std::string_view name = "jageflow"; };
// A lake's closed rings in local XZ. The first is the shore and the rest are islands.
struct LakeOutline {
    schema::Buffer<Vec2, 16> points;
    schema::Buffer<std::uint32_t, 2> islands;
    schema::Buffer<std::uint32_t, 3> smooth;
    float chord_error = 0.05f;
};

struct Water {
    WaterKind kind = WaterKind::Lake;
    Vec3 size{10, 2, 10};              // lake: the box in the entity's space, its top face the surface
    Vec2 flow{0, 0};                   // lake: m/s in the entity's xz plane
    float flow_speed = 1;              // river: m/s downstream
    float depth = 2;                   // river: m below the ribbon for buoyancy
    float flow_cycle = 4;              // s of the two flow phases' cross-fade
    // look
    Color deep_color{0.01f, 0.05f, 0.05f, 1};
    Color shallow_color{0.08f, 0.22f, 0.18f, 1};
    Color scatter_color{0.02f, 0.16f, 0.15f, 1};
    float scatter = 1;                 // the strength of scatter_color; 0 none
    float clarity = 4;                 // m of visibility through the water
    float roughness = 0.06f;
    float foam = 0.6f;
    float flow_foam = 1;               // foam where a flow field shears, at full surface detail (manual 37, "Flow foam")
    float flow_streaks = 1;            // streak lines along a flow field's stream
    float detail = 1;                  // the fine ripples near the camera (manual 37); 0 none
    float wake_slope = 1;              // the artist's gain on the wakes' wave slopes (manual 37, "Wakes"); 1 as computed
    float wake_foam = 1;               // the artist's gain on the wakes' foam; 1 as computed
    float ripple_scale = 1;            // the ripples this many times shorter, a whole number (manual 37, "A body's own ripples")
    float ripple_strength = 1;         // gain on the ripples' slopes; 1 the world's
    float ripple_edge = 15;            // lake: the band (box units) inside the stretches of its sides another body meets and beside the rivers inside it; river: m inside the banks a lake meets; 0 none
    // lake: shore surf (manual 37, "Shore surf"): waves running up the beach; surf_height 0 draws today's shore
    float surf_height = 0;             // m of the breaking wave
    float surf_wavelength = 24;        // m between crests offshore of the band
    float surf_speed = 6;              // m/s of the crests offshore of the band
    float surf_band = 16;              // m of the breaking band seaward of the still-water line
    float surf_reach = 8;              // m up the beach the longest swash runs
    float surf_foam = 1;               // gain on the band's and the swash's foam
    float surf_variation = 0.5f;       // 0 to 1: how much height and arrival vary from wave to wave
    float surf_breakup = 0.5f;         // 0 to 1: how far the foam breaks up along the crests and into patches
    float surf_channels = 1;           // 0 to 1: how far the sheet drains back in channels, each wave at its own pace
    float surf_drying = 5;             // s the wet sand dries in; 0: by the period
    // under water (manual 37, "Underwater"), 0 to 1 each
    float caustics = 0;                // the light the waves focus on the ground, seen from above and below; 0 none
    float shafts = 0.5f;               // shafts of sunlight around a camera in the water, at full surface detail
    float underwater_distortion = 0.3f; // how far the picture of a camera in the water sways
    schema::AssetRef<WaterFlowTag> flow_field{};
    // lake: how much of the swell reaches a place (manual 37, "Surf exposure"): a texture's red over a world rectangle, 0 none to 1 all
    schema::AssetRef<WaterExposureTag> surf_exposure{};
    Vec2 surf_exposure_min{0, 0};      // m, the rectangle's least world x and z
    Vec2 surf_exposure_max{0, 0};      // m, its greatest
    schema::StringId bank_rule{}, bank_edits{};
    std::uint32_t bank_seed = 1;
};
// A texture that `surf_exposure` names changed (0: any): the next look reads it anew and keeps the old map until then.
void forget_surf_exposure(std::uint64_t asset);

// One point of a buoyant hull, in the body's space: a sphere of `radius` whose submerged volume floats it.
struct BuoyancyPoint {
    Vec3 position{};
    float radius = 0.5f;
};
// A floating body: its RigidBody's Transform poses the points; forces are queued at the points in the late simulation before the
// physics step, from the deterministic sampler.
struct Buoyant {
    schema::Buffer<BuoyancyPoint, 6> points;
    float density = 1025;              // kg per cubic metre of the water
    float drag = 0.8f;                 // per second, the hull's velocity relative to the water at a submerged point
    float vertical_drag = 2.5f;        // per second, heave damping at a submerged point
    float roll_limit = 0;              // degrees; 0: none; beyond it a righting torque
    float roll_stiffness = 2;          // the righting torque per degree beyond the limit, in units of mass * g * 1 m / 10
    float submerged = 0;               // written: the share of the points' volume under water
};

void link_water_components() noexcept;

// A lake's or river's flow as data (manual 37, "Flow fields"): cells of velocity (m/s) and turbulence (0 to 1) over a world rectangle,
// rows along +z; runtime data beside the entity, not a component. Outside the rectangle the body flows as its Water says.
struct FlowCell { float vx = 0, vz = 0, turbulence = 0; };
struct RiverDrop {
    Vec3 lip{}, foot{};
    float width = 0, height = 0, discharge = 0;
    Vec2 velocity{};
};
struct FlowPaint {
    Vec2 centre{};
    float radius = 0;
    FlowCell current{};
    float weight = 1;
};
enum class RiverOutlet : std::uint32_t { None, River, Lake, Sea };
struct RiverBand {
    Vec3 left{}, right{};
    float depth = 0, fall = 0;  // wet depth and descent since the lip
};
struct FlowField {
    Vec2 min{}, max{};                 // the world rectangle (x, z)
    std::uint32_t width = 0, height = 0;
    std::vector<FlowCell> cells;       // width x height, row 0 at min z
    std::vector<std::uint8_t> white_water{};  // 0 to 255, independent of drops
    std::uint64_t source = 0;
    std::vector<FlowPaint> paint{};
    std::vector<RiverDrop> drops{};
    std::vector<RiverBand> sheet{};
    RiverOutlet outlet = RiverOutlet::None;
    bool from_banks = false;  // made from a river's banks: a still cell is dry land, and foam lies where the water breaks
};
inline constexpr std::uint32_t kMaxFlowFieldCells = 1024;  // per side

namespace detail {
[[nodiscard]] bool validate_flow_grid(const FlowField& field, std::size_t cells, std::size_t white, std::string& error);
}
[[nodiscard]] bool encode_flow_field(const FlowField& field, std::vector<std::uint8_t>& bytes, std::string& error);
[[nodiscard]] bool write_flow_file(std::string_view path, const FlowField& field, std::string& error);
[[nodiscard]] bool decode_flow_field(std::span<const std::uint8_t> bytes, FlowField& field, std::string& error);
[[nodiscard]] bool paint_flow(FlowField& field, FlowPaint stroke, std::string& error);
// false (and an Error) without Water, for an empty rectangle, too many cells, a wrong cell count or a value that is not finite
bool set_flow_field(ecs::World& world, ecs::Entity entity, FlowField field);
void clear_flow_field(ecs::World& world, ecs::Entity entity);
[[nodiscard]] std::uint64_t water_asset_revision() noexcept;  // wakes an idle view after a background read
// Runtime current first, then the ready asset. Empty when neither is present or the entity is gone.
struct RiverReach { double min_x = 0, min_z = 0, max_x = 0, max_z = 0; };  // the rectangle of a group of neighbouring bands of a sheet
struct StoredFlowField {
    FlowField field;
    std::uint64_t generation = 0;
    std::vector<std::uint16_t> texels;
    core::Vec3d origin{};  // the override's frame, zero for an authored grid
    std::vector<RiverReach> reaches{};  // of field.sheet, kReachBands bands each; a sample skips the groups that do not hold its point
};
[[nodiscard]] std::shared_ptr<const StoredFlowField> flow_field(const ecs::World& world, ecs::Entity entity);
// The water clock of lakes and rivers (manual 37, "The water clock"): their flow, foam, wakes and ripples run on it when set.
void set_surface_time(ecs::World& world, double seconds);
void clear_surface_time(ecs::World& world);
// true and the seconds when a surface time is set
[[nodiscard]] bool surface_time(const ecs::World& world, double& seconds);
// The ripples' own evolution (manual 37, "The water clock"): set, a world's lake cascades evolve on it while drift and wakes keep the
// surface time; unset, they follow the surface time, else the presentation clock.
void set_surface_evolution_time(ecs::World& world, double seconds);
void clear_surface_evolution_time(ecs::World& world);
[[nodiscard]] bool surface_evolution_time(const ecs::World& world, double& seconds);
// Per-body uniform flow drift integrated in double over water-clock seconds (manual 37, "Uniform flow drift").
struct UniformFlowSegment { double time = 0; Vec2 velocity{}; };
struct UniformFlowDrift { Vec2 offset0{}, offset1{}; float blend = 0; bool active = false; };
struct UniformFlowHistory {
    bool started = false;
    Vec2 initial{};
    std::vector<UniformFlowSegment> changes;
    void observe(double seconds, Vec2 velocity);
    [[nodiscard]] UniformFlowDrift evaluate(double seconds, float flow_cycle) const noexcept;
};
// A vessel's wake sample (manual 37, "Wakes"): where it was (world x, z, moved with the flow since), heading in degrees (0 along +z,
// 90 along +x), speed through the water in m/s, seconds since.
struct WakeSample {
    double x = 0, z = 0;
    float heading = 0;
    float speed = 0;
    float age = 0;
    float propeller = 1;               // the propeller's load (0 to 1) when the sample was laid; the track's propeller scales it
};
// A vessel's wake: its hull and propeller and its samples newest first (the first at age 0, the vessel now); `time` is the clock's
// seconds the ages count back from, which anchors the wake's foam pattern to the water.
struct WakeTrack {
    float length = 12;                 // m, the hull at the waterline
    float beam = 3.5f;                 // m
    float bluntness = 0.5f;            // 0 a sharp bow to 1 a square one
    float propeller = 0.5f;            // 0 to 1: the wash behind the stern
    double time = 0;
    std::vector<WakeSample> samples;
};
// Registers a track for the current step; the tracks of a world are cleared at the start of each simulation step (the system
// `water.wake.clear`), and by clear_wakes where no simulation runs. The wake field is a pure function of the tracks registered.
void submit_wake(ecs::World& world, WakeTrack track);
void clear_wakes(ecs::World& world);
[[nodiscard]] std::vector<WakeTrack> wakes(const ecs::World& world);
// A vessel that held its speed (m/s), rate of turn (degrees a second) and propeller load (0 to 1) for `history` s up to `time`, now at
// (x, z) with `heading`: samples now and where the clock passed a multiple of kWakeSampleSeconds, newest first (tests, captures).
[[nodiscard]] WakeTrack steady_wake(double x, double z, float heading, float speed, float turn_rate, float history, double time, float length, float beam, float bluntness, float propeller, float load = 1);
// Wall time of the system `water.wake.emit` since the process started, and its runs.
void wake_emit_stats(std::uint64_t& ns, std::uint64_t& runs);
// the seconds between a WakeEmitter's stored samples
inline constexpr double kWakeSampleSeconds = 0.5;
// A vessel that keeps its own track: `water.wake.emit` samples the Transform each time the water's clock (surface time, else simulation
// time) passes a multiple of kWakeSampleSeconds; each sample drifts with the flow where it was laid.
struct WakeEmitter {
    float length = 12;                 // m
    float beam = 3.5f;                 // m
    float bluntness = 0.5f;            // 0 sharp to 1 square
    float propeller = 0.5f;            // 0 to 1
    float history = 60;                // s of track kept
    float load = 1;                    // 0 to 1: the propeller's load now, written into each new sample
};

// The sea state: what the spectrum is built from (the Ocean's fields with its preset and the weather applied).
struct SeaState {
    std::uint32_t seed = 1234;
    float wind_speed = 11, wind_direction = 30, fetch_km = 550, depth = 100, swell = 0.8f, spread = 0.2f, detail = 1, choppiness = 1;
    float tiles[3] = {512, 96, 18};
    std::uint32_t sampler_modes = 1024;
    friend bool operator==(const SeaState&, const SeaState&) = default;
};
[[nodiscard]] SeaState sea_state(const Ocean& ocean);
// The weather's wind half applied (Follow): the wind speed's point on the curve through the Calm, Swell, Storm and Hurricane seas.
[[nodiscard]] SeaState sea_state(const Ocean& ocean, const weather::ResolvedWeather& quantized);
[[nodiscard]] std::uint64_t fingerprint(const SeaState& s);
// The spectrum's peak period in seconds: 2 pi over the JONSWAP peak of the state's wind and its fetch up to full development.
[[nodiscard]] double peak_period(const SeaState& s);
// The growth law's Hs the spectrum is scaled to, gHs/U2 = 0.0016 sqrt(gF/U2) up to full development; continuous in the wind (manual 37).
[[nodiscard]] float growth_law_wave_height(const SeaState& s);
// The whitecap share of the open ocean at a wind speed (m/s at 10 m): Monahan and O'Muircheartaigh's 3.84e-6 U^3.41, at most 1.
[[nodiscard]] float whitecap_share(float wind_speed);

constexpr float kGravity = 9.81f;
constexpr std::uint32_t kReferenceSize = 256;  // the lattice the draws and the cascade bands refer to, whatever a table's size

// One cascade's initial spectrum: size x size modes, four floats each: h0(k) and conj(h0(-k)) (Tessendorf). Float on purpose: the
// GPU uploads these bits and the sampler reads the same values.
struct Spectrum {
    std::uint32_t size = 0;
    float tile = 0, k_min = 0, k_max = 0;
    std::vector<float> data;
};
// `band`: the table size whose Nyquist ends the cascade's band (the sampler's the reference lattice, a GPU table its own size);
// `larger`: the larger cascade's table size, whose Nyquist starts it (0: `band`).
[[nodiscard]] Spectrum build_spectrum(const SeaState& s, std::uint32_t cascade, std::uint32_t size, std::uint32_t band = kReferenceSize, std::uint32_t larger = 0);
[[nodiscard]] double dispersion(double k, double depth);

// What the sampler answers at a point and time (NaN at a point that is not finite): the surface height above it (y, sea level 0), its
// normal, the water's velocity there (orbital motion), and the displacement of the surface point that lands on the query point.
struct OceanSample {
    float height = 0;
    Vec3 normal{0, 1, 0};
    Vec3 velocity{};
    Vec3 displacement{};
};

// The sea the GPU displaces by at every tier: the most energetic modes of the two large cascades, each on its cascade's texel lattice
// with the bilinear weights of the four texels around a point, as the cascades are read (manual 37); deterministic.
class Sampler {
public:
    explicit Sampler(const SeaState& s);
    [[nodiscard]] OceanSample sample(double x, double z, double seconds) const;
    // The per-mode time terms of one moment: computed once, then any number of points sample against them.
    [[nodiscard]] std::vector<double> phase(double seconds) const;
    // The same, kept for the last moment asked (buoyancy and sample_water at one step share it); safe from any thread.
    [[nodiscard]] std::shared_ptr<const std::vector<double>> phase_at(double seconds) const;
    [[nodiscard]] OceanSample sample(const std::vector<double>& phase, double x, double z) const;
    // The displacement (x, height, z) of the surface point whose rest position is (x, z): where the grid's vertex there is drawn.
    [[nodiscard]] Vec3 displacement(const std::vector<double>& phase, double x, double z) const;
    [[nodiscard]] float height(double x, double z, double seconds) const { return sample(x, z, seconds).height; }
    [[nodiscard]] std::uint32_t mode_count() const noexcept { return static_cast<std::uint32_t>(modes_.size()); }
    [[nodiscard]] float significant_wave_height() const noexcept { return hs_; }
    // Every mode's amplitude summed: the most the sampled height reaches over unbounded time, when the modes' phases align.
    [[nodiscard]] double amplitude_sum() const noexcept { return amplitude_sum_; }
    [[nodiscard]] const SeaState& state() const noexcept JAGE_LIFETIMEBOUND { return state_; }
    // a mode of cascade `cascade` at lattice index (m, n) of the 256 table, with its mirror when `weight` is 2
    struct Mode { double kx, kz, omega, ux, uz, ar, ai, br, bi, weight; std::uint32_t cascade; std::int32_t m, n; };
    [[nodiscard]] std::span<const Mode> modes() const noexcept JAGE_LIFETIMEBOUND { return modes_; }
    // The sampler's eight fields at a rest position: height, x and z displacement, x and z slope, vertical, x and z velocity
    // (`all` false: the horizontal displacement only); what sample blends when seas meet at a zone's border.
    void fields(const std::vector<double>& phase, double x, double z, double out[8], bool all) const { field(phase, x, z, out, all); }
    // The same for many rest positions (`out` eight a point), each point's bits those of fields: the modes are read once for a group
    // of points (manual 37, "Buoyancy cost").
    void fields_many(const std::vector<double>& phase, std::span<const double> x, std::span<const double> z, std::span<double> out, bool all) const;
    // sample for many points, each point's bits those of sample(phase, x, z).
    void sample_many(const std::vector<double>& phase, std::span<const double> x, std::span<const double> z, std::span<OceanSample> out) const;
    // Every non-zero mode of the three tables: what the GPU would displace by without the sampler's selection.
    [[nodiscard]] static Sampler full_band(const SeaState& s);
    static constexpr std::uint32_t kSampledCascades = 2;
private:
    Sampler() = default;
    void build(const SeaState& s, std::uint32_t count, std::uint32_t cascades);
    // `all` false: the horizontal displacement only (the rest-position iterations)
    void field(const std::vector<double>& phase, double x, double z, double out[8], bool all) const;
    struct PhaseCache;
    SeaState state_;
    std::vector<Mode> modes_;
    std::uint32_t group_end_[3]{};     // modes_ is grouped by cascade: the end of each group
    std::int32_t m_lo_[3]{}, m_hi_[3]{}, n_lo_[3]{}, n_hi_[3]{};
    float hs_ = 0;
    double amplitude_sum_ = 0;
    std::shared_ptr<PhaseCache> cache_;
};
// The sampler of a sea state, built once and kept (32, the least recently used goes; sampler_builds counts the builds); any thread.
[[nodiscard]] std::shared_ptr<const Sampler> sampler_for(const SeaState& s);
[[nodiscard]] std::uint64_t sampler_builds() noexcept;
// Builds a sea state's sampler on a top-level job unless it is kept or building; sampler_for waits for one still building.
void prefetch_sampler(const SeaState& s);
// The sampler_for calls that found their sea neither kept nor built: each built it in place or waited for its prefetch.
[[nodiscard]] std::uint64_t sampler_stalls() noexcept;

// Per cascade and texel of a size x size table (cascades in order, rows of z): 1 where the GPU's displacement carries the mode, 0 where
// only the slopes, stretch and foam do; the reference lattice keeps the sampler's modes of the two large cascades, other sizes all.
[[nodiscard]] std::vector<float> displacement_mask(const SeaState& s, std::uint32_t size);

class DryVolumes;  // dry.hpp

// The world's water at a step: the ocean's sea state (the weather's staircase applied) and level, and its weather zones' seas, mixed
// at a rest position by the zones' weights as the renderer mixes its cascades (manual 37, "The sea in weather zones").
struct OceanBinding {
    bool present = false;
    ecs::Entity entity{};
    float level = 0;
    SeaState state;                    // the sea outside every zone
    std::shared_ptr<const Sampler> sampler;
    std::vector<weather::ResolvedZone> zones;           // with the ocean following the weather: the zones in blending order
    std::vector<std::uint32_t> zone_sea;                // per zone: its sea in `seas`
    std::vector<SeaState> seas;                         // seas[0] is `state`, then the zones' distinct sea states
    std::vector<std::shared_ptr<const Sampler>> samplers;  // per sea (with_sampler)
    core::geo::Mat3d phase_rotation{};                     // current scene axes into the anchor's tangent plane, the vertical kept
    core::Vec3d phase_height{};                            // the phase shift per metre above the scene's zero height, positions only
    core::Vec3d phase_offset{};
    core::Vec3d scene_zero{};                              // the scene's zero in the coordinates the sea is sampled in: a Flat world's origin
    bool refused = false;                                  // the origin has no authored frame: no sea, no water drawn
    std::shared_ptr<const DryVolumes> dry;                 // where the ocean stays out (dry.hpp); null without a volume
    bool surf = false;                                     // sampling adds the shore surf of the ocean and the lakes (with_sampler)
    float surf_bound = 0;                                  // m the ocean's shore surf lifts it at most
};
// No sea for a point whose surface over it lies at world y `surface`: the point or, when it stands above it, that surface is in a dry
// volume; the volumes of `own` and below it do not count (a hull floats beside its own dry inside).
[[nodiscard]] bool sea_kept_out(const OceanBinding& ocean, Vec3 point, float surface, ecs::Entity own = {});
// The sea states a world holds, its own and its zones' distinct ones: a zone of a further state reads the world's sea, and the
// editor refuses the zone that would make one (manual 37, "The sea in weather zones").
inline constexpr std::size_t kMaxSeas = 16;
// `with_sampler` false: the sea states and level only (the renderer evolves its own tables).
[[nodiscard]] OceanBinding ocean_at(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, bool with_sampler = true);
[[nodiscard]] core::Vec3d surface_phase_position(const OceanBinding& ocean, core::Vec3d current) noexcept;
// The share of each sea at a rest position (x, z) at the sea level, `out` sized like `seas`: 1 for the world's outside every zone,
// each zone in turn moving its weight onto its own sea.
void sea_weights(const OceanBinding& ocean, double x, double z, std::span<double> out);
// The time terms of every sea at a moment (each sampler's phase_at), and the blended sea at a point and at a rest position.
[[nodiscard]] std::vector<std::shared_ptr<const std::vector<double>>> sea_phases(const OceanBinding& ocean, double seconds);
[[nodiscard]] OceanSample sample_sea(const OceanBinding& ocean, std::span<const std::shared_ptr<const std::vector<double>>> phases, double x, double z);
// sample_sea for many points, each point's bits those of sample_sea (buoyancy samples every body's points through it at once).
void sample_sea_many(const OceanBinding& ocean, std::span<const std::shared_ptr<const std::vector<double>>> phases, std::span<const double> x, std::span<const double> z, std::span<OceanSample> out);
[[nodiscard]] Vec3 sea_displacement(const OceanBinding& ocean, std::span<const std::shared_ptr<const std::vector<double>>> phases, double x, double z);
// The water surface over a world point at `seconds` (the ocean, then lakes and rivers that contain the point): false when none, as in a
// dry volume without a lake or river.
struct SurfaceSample { float height = 0; Vec3 normal{0, 1, 0}; Vec3 velocity{}; ecs::Entity surface{}; };
[[nodiscard]] bool sample_surface(ecs::World& world, const OceanBinding& ocean, Vec3 point, double seconds, SurfaceSample& out);
// The same for a point in double world coordinates; the normal and velocity are along the scene's axes.
[[nodiscard]] bool sample_surface_world(ecs::World& world, const OceanBinding& ocean, const schema::Vec3d& point, double seconds, SurfaceSample& out);
// The same for one call at a step's seconds as the simulation clock counts them, buoyancy's time terms (gameplay, effects, tools).
[[nodiscard]] bool sample_water(ecs::World& world, Vec3 point, std::uint64_t step, std::uint32_t base_hz, SurfaceSample& out);
[[nodiscard]] bool sample_water_world(ecs::World& world, const schema::Vec3d& point, std::uint64_t step, std::uint32_t base_hz, SurfaceSample& out);

// The sea at a point continuous across the weather's stairs, a pure function of step and point (manual 37, "The sea at a point"):
// each sea's height between its stair and the next by the continuous progress, the growth law's Hs and Monahan's whitecaps.
struct SeaPoint {
    bool present = false;              // the world has an ocean
    bool dry = false;                  // a dry volume keeps it from the point; the values are the sea's around the volume
    float surface = 0;                 // world y of the sea's surface over the point
    float significant_wave_height = 0; // growth_law_wave_height of the continuous sea state at the point
    float whitecaps = 0;               // whitecap_share of its wind
    std::uint32_t seas = 0;            // the sea states sampled: a share at the point, between stairs both
};
[[nodiscard]] SeaPoint sea_point(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position);
// Builds on jobs the samplers sea_point needs here now and on each sea's next two stairs, zones within `reach` metres included (manual 37).
void prefetch_sea_point(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position, double reach = 100);

// Buoyancy for every Buoyant body of a world at one step (the system `water.buoyancy` does this before `physics.step`).
void apply_buoyancy(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds, float dt);
// The crest bound over the sea level: three significant wave heights of the highest of the world's sea and its zones' seas (12
// standard deviations of the height, a statistical bound: manual 37, "Buoyancy cost"); 0 without an ocean.
[[nodiscard]] float crest_bound(const OceanBinding& ocean);
// The short path of a body whose every point's sphere is above the crest bound: its points skip the sampler, with the forces
// sampling them gives. On by default; off for its measurement and its test.
void buoyancy_short_path(bool on) noexcept;
// Wall time spent in apply_buoyancy since the process started, and its runs (the profiler panel's numbers come from its zone).
void buoyancy_stats(std::uint64_t& ns, std::uint64_t& runs);
// The same split into its parts since the process started (manual 37, "Buoyancy cost"): the shared time terms (the bodies, the
// binding and every sea's phases), the points through the sampler, the forces through physics; the points sampled and short-pathed.
struct BuoyancyCost { std::uint64_t runs = 0, total_ns = 0, time_terms_ns = 0, points_ns = 0, forces_ns = 0, points = 0, dry_points = 0; };
[[nodiscard]] BuoyancyCost buoyancy_cost();

// A preset by the commands' spelling of it, calm to custom; false for another word.
[[nodiscard]] bool ocean_preset_from(std::string_view name, OceanPreset& out);

// The divergence of the band-limited sampler from the full band over a grid of points and times: RMS and max in metres.
struct Divergence { double rms = 0, max = 0, hs = 0; std::uint32_t modes = 0, full_modes = 0; double sample_us = 0; };
[[nodiscard]] Divergence measure_divergence(const SeaState& s, std::uint32_t points, std::uint32_t times);

}  // namespace jage::water

JAGE_SCHEMA_TRAITS_NAMED(jage::water::Ocean, "Ocean");
JAGE_SCHEMA_TRAITS_NAMED(jage::water::LakeOutline, "LakeOutline");
JAGE_SCHEMA_TRAITS_NAMED(jage::water::Water, "Water");
JAGE_SCHEMA_TRAITS_NAMED(jage::water::BuoyancyPoint, "BuoyancyPoint");
JAGE_SCHEMA_TRAITS_NAMED(jage::water::Buoyant, "Buoyant");
JAGE_SCHEMA_TRAITS_NAMED(jage::water::WakeEmitter, "WakeEmitter");

JAGE_FP_STRICT_END
