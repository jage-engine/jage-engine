#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/weather/weather.hpp"

JAGE_FP_STRICT_BEGIN

// The clouds' CPU half (manual 38, "The cloud model"): the cloud types' columns, the weather map and the baked shape noise. Integer
// hashes and float arithmetic in a fixed order, so every machine and worker count makes the same bytes.
namespace jage::weather {

// A cloud type's column in metres: its base, its thinnest and thickest cloud, the share of the column over which the density ramps in
// at the base and from which it tapers towards the top, and how far the top spreads out (the anvil, 0 to 1).
struct CloudTypeColumn { float base = 0, thin = 0, thick = 0, ramp = 0, taper = 0, anvil = 0; };
// The anchors stratus, stratocumulus, cumulus and cumulonimbus at type 0, 1/3, 2/3 and 1 for a deck whose cumulus base is `altitude`
// and whose typical cumulus is `thickness` thick (Weather.cloud_altitude and cloud_thickness).
inline constexpr std::size_t kCloudTypes = 4;
using CloudTypeColumns = std::array<CloudTypeColumn, kCloudTypes>;
[[nodiscard]] CloudTypeColumns cloud_type_columns(float altitude, float thickness);
// The column of a type between two anchors, linear in the type.
[[nodiscard]] CloudTypeColumn cloud_type_column(const CloudTypeColumns& anchors, float type);

// The weather map (manual 38, "The field of clouds"), RGBA8: R (kFar - reach) / kSpan, clouded where the reach lies under cloud_reach(cover),
// G the cloud type, B the nearest dome's offset like R, A the root of the highest dome's height over its radius, over kSteepest.
struct WeatherMapInputs {
    std::uint32_t seed = 1;
    float cloud_type = 0.62f;
};
[[nodiscard]] WeatherMapInputs weather_map_inputs(const ResolvedWeather& w);
struct WeatherMap {
    static constexpr std::uint32_t kSize = 1024;
    static constexpr double kTexel = 96;
    static constexpr float kFar = 1040, kSpan = 2295, kSteepest = 9;   // 9 m a byte
    std::int64_t origin[2] = {0, 0};   // the texel index of the window's first texel along x and z
    float type = 0, type_min = 0, type_max = 0;  // the type it is built at and the types the window holds
    std::vector<std::uint8_t> rgba;
    // RGBA8, of the cloud a texel belongs to: R its place in the sky's spread of bases (1 the lowest, 128 the middle, 255 the highest),
    // G and B the way to its centre along x and z, 128 none, kCentre metres a byte
    std::vector<std::uint8_t> clouds;
    static constexpr float kCentre = 32;
    std::uint64_t hash = 0;            // xxh64 of rgba
};
// The reach from which a cover clouds the plan, in metres, and the share of the plan that lies nearer than a reach
[[nodiscard]] float cloud_reach(float coverage);
[[nodiscard]] float cloud_share(float reach);
// Where clouds gather at a point of the drifted plan, 0 to 1: a cover c clouds where this exceeds 1 - c
[[nodiscard]] float cloud_placement(std::uint32_t seed, double x, double z);
// The map at a point of the drifted plan before its channels are bytes, the type within the window's spread around the inputs' (what
// build_weather_map_rows writes per texel; the sun's disc reads it, manual 38); it looks for clouds no further than a reach of `limit`
struct WeatherMapTexel { float reach = WeatherMap::kFar, type = 0, offset = WeatherMap::kFar, steep = 1, level = 0, centre_x = 0, centre_z = 0; };
[[nodiscard]] WeatherMapTexel weather_map_texel(const WeatherMapInputs& in, double x, double z, float limit = WeatherMap::kFar);
// A cloud is a group of domes over the plan: a place, the reach its outline draws back by, its height over its radius, and a value of the
// cloud's own that blends as those do (the weather map: its place in the sky's spread; a cloud at a summit: its base)
struct CloudDome { float x = 0, z = 0, offset = 0, steep = 1, level = 0, cloud_x = 0, cloud_z = 0; };  // the last two its cloud's centre
// The window's first texel for a centre in the drifted plan: it moves in steps of kSize / 8 texels.
[[nodiscard]] std::array<std::int64_t, 2> weather_map_origin(double centre_x, double centre_z);
// The map around a centre, its rows on the job system.
[[nodiscard]] WeatherMap build_weather_map(const WeatherMapInputs& in, double centre_x, double centre_z);
// The same map over several frames: start sets the window and zeroes the texels, rows fills [first, first + count), finish hashes.
[[nodiscard]] WeatherMap start_weather_map(const WeatherMapInputs& in, double centre_x, double centre_z);
void build_weather_map_rows(const WeatherMapInputs& in, WeatherMap& m, std::uint32_t first, std::uint32_t count);
void finish_weather_map(WeatherMap& m);

// The baked noises (manual 38, "The shape noise", "Detail"): the shape, the detail every kDetailTile metres (billowy,
// wispy, a curl), the column means' table.
struct CloudNoise {
    static constexpr std::uint64_t kShapeHash = 0xc63ad4f8065b0d71ull, kDetailHash = 0xd9e650549293b29aull;  // what build_cloud_noise makes
    static constexpr std::uint32_t kSize = 128;
    static constexpr float kTile = 6000;
    static constexpr std::uint32_t kDetailSize = 32;
    static constexpr float kDetailTile = 600;
    static constexpr std::uint32_t kMeanSize = 64;
    // the quantiles build_cloud_noise makes (bins of 1/4096): the CPU's column means without the bytes (weather.clouds checks them)
    static constexpr std::array<float, 8> kQuantiles{0.0f, 757.0f / 4096.0f, 1338.0f / 4096.0f, 1749.0f / 4096.0f, 2096.0f / 4096.0f, 2429.0f / 4096.0f, 2801.0f / 4096.0f, 4095.0f / 4096.0f};
    static constexpr float kDeckFill = 0.643679f;  // a closed deck's mean density over its cells (deck_fill over deck_cells, weather.clouds checks it)
    std::vector<std::uint8_t> rgba, detail;
    std::uint64_t hash = 0, detail_hash = 0;
    double build_ms = 0;
    // the shape (cloud_noise_shape) at the quantiles 0, 1/7 to 1: a cover c thresholds at 1 - c
    std::array<float, 8> quantiles{};
    // kMeanSize^2: the thresholded density's expectation over the quantiles, by the profile along x and the cover along y, 0 to 1 each
    std::vector<float> mean;
    std::vector<std::uint8_t> cells;  // deck_cells
    float fibre = 0;                  // cloud_cirrus_fibre_mean
};
// the closed deck's cells (manual 38, "The closed deck"): the shape's first two Worley octaves where its trilinear read at y = 0 meets them
[[nodiscard]] std::uint8_t deck_cell(const CloudNoise& noise, std::uint32_t x, std::uint32_t z);
// the cells' texture over the noises' period of 24 km, kDeckSize^2 RGBA8: r the cells, g the rolls of a stratiform deck, b the lobes of a storm
inline constexpr std::uint32_t kDeckSize = 4 * CloudNoise::kSize;
[[nodiscard]] std::vector<std::uint8_t> deck_cells(const CloudNoise& noise);
// the low tier's cloud relief, a tile of kLayerReliefSize^2 RGBA8 (manual 38, "The layer tier"): r the lumps, g and b their slopes over x and z
// around a half, a the small bumps
inline constexpr std::uint32_t kLayerReliefSize = 256;
inline constexpr double kLayerReliefTile = 3072;  // m the tile spans (sky_clouds.slang's kLayerTile)
inline constexpr float kLayerBend = 0.09f;        // the least slope a ray meets the layer with (sky_clouds.slang's)
[[nodiscard]] std::vector<std::uint8_t> layer_relief();
// its r and a at a place of the drifted plan, 0 to 1, without the tile's bytes
struct LayerRelief { float lumps = 0, bumps = 0; };
[[nodiscard]] LayerRelief layer_relief_at(double x, double z);
// a closed deck's density at a filtered cell of 0 to 1 over the one at a cell's centre, as the march takes it
[[nodiscard]] float deck_fill(float cell);
// a texel's shape from its four bytes, as the march computes it from the filtered texel: the noise cut along its finer cells' borders
[[nodiscard]] float cloud_noise_shape(const std::uint8_t* rgba);
[[nodiscard]] float cloud_noise_shape(float r, float g, float b, float a);
// the march's density without its detail, which carves its mean: `threshold` the shape's quantile at 1 - cover, `height` the share of the column's
[[nodiscard]] float cloud_density(float shape, float profile, float cover, float threshold, float height);
// a cirrus fibre's mean over the detail noise's texels, as clouds.slang's cirrus_fibre computes it from a texel
[[nodiscard]] float cloud_cirrus_fibre_mean(const CloudNoise& noise);
// the thresholded density's expectation over the shape noise for a profile and a cover (the march's column mean), its foot `gain` times as steep
[[nodiscard]] float cloud_column_mean(const std::array<float, 8>& quantiles, float profile, float cover, float gain = 1);
[[nodiscard]] CloudNoise build_cloud_noise();
// the hashes, the quantiles and the means' table of noise bytes built before (a cache's)
[[nodiscard]] CloudNoise cloud_noise_of(std::vector<std::uint8_t> rgba, std::vector<std::uint8_t> detail);
// The shape and detail noises from the derivation cache under `directory`, their hashes checked; built and stored there when missing or
// damaged. `cached` says which (manual 38, "The cloud model").
[[nodiscard]] CloudNoise load_cloud_noise(std::string_view directory, bool& cached);
// The same off the frame: a background job reads the cache, a missing noise's planes are built one to a background job, so no frame's wait runs
// one; dropped, it stops at the next plane.
class CloudNoiseLoad {
public:
    explicit CloudNoiseLoad(std::string_view directory);
    ~CloudNoiseLoad();
    CloudNoiseLoad(const CloudNoiseLoad&) = delete;
    CloudNoiseLoad& operator=(const CloudNoiseLoad&) = delete;
    [[nodiscard]] bool done() const noexcept;
    // null until done; every holder of the load gets the same noises, however often one asks
    [[nodiscard]] std::shared_ptr<const CloudNoise> noise(bool& cached) const;
    // Plane counts stay zero before a build and on a cache hit.
    struct Progress { std::size_t built = 0, in_flight = 0, total = 0; };
    [[nodiscard]] Progress progress() const noexcept;
private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace jage::weather

JAGE_FP_STRICT_END
