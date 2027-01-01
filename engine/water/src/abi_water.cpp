// The script ABI of water, weather and sky (manuals 37 and 38, "C#"): the water at a point, the ocean's wave height, the resolved
// weather, the wind and the sky's bodies at a step; the water library fills the weather's rows too, both are in every profile.
#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/water.hpp"
#include "flow_asset.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water {
namespace {

ecs::World* world_of(JageWorld* w) { return w != nullptr ? &scripting::world_of(w) : nullptr; }

std::int32_t water_sample(JageWorld* world, const float* point, std::uint64_t step, std::uint32_t base_hz, float* out, std::uint64_t* surface) {
    ecs::World* w = world_of(world);
    if (w == nullptr || point == nullptr || out == nullptr || base_hz == 0) return 0;
    SurfaceSample s;
    if (!sample_water(*w, {point[0], point[1], point[2]}, step, base_hz, s)) return 0;
    const float v[7] = {s.height, s.normal.x, s.normal.y, s.normal.z, s.velocity.x, s.velocity.y, s.velocity.z};
    for (int i = 0; i < 7; ++i) out[i] = v[i];
    if (surface != nullptr) *surface = s.surface.id();
    return 1;
}

std::int32_t water_set_flow_field(JageWorld* world, std::uint64_t id, const float* rect, std::uint32_t width, std::uint32_t height, const float* cells, std::uint32_t count) {
    ecs::World* w = world_of(world);
    if (!w || !rect || !cells || !width || !height || width > kMaxFlowFieldCells || height > kMaxFlowFieldCells || count != width * height) {
        core::emit(core::Severity::Error, "water", "water_set_flow_field needs a world, a rectangle and width x height cells of 1 to 1024 per side");
        return 0;
    }
    FlowField field{{rect[0], rect[1]}, {rect[2], rect[3]}, width, height, {}};
    const auto entity = ecs::Entity::from_id(id);
    if (!detail::valid_rectangle(field) || !w->alive(entity) || !w->get_read<Water>(entity)) {
        core::emit(core::Severity::Error, "water", "water_set_flow_field needs Water and a nonempty finite rectangle");
        return 0;
    }
    field.cells.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) field.cells.push_back({cells[3 * i], cells[3 * i + 1], cells[3 * i + 2]});
    return set_flow_field(*w, entity, std::move(field)) ? 1 : 0;
}

std::int32_t water_write_flow_file(const char* path, std::uint32_t length, const float* rect, std::uint32_t width, std::uint32_t height,
                                   const float* cells, std::uint32_t count, const std::uint8_t* white, std::uint32_t white_count) {
    const auto fail = [](const std::string& reason) -> std::int32_t { core::emit(core::Severity::Error, "water", reason); return 0; };
    if (!path || !rect || (count && !cells) || (white_count && !white)) return fail("JAGEFLOW needs a path, rectangle and storage for the supplied arrays");
    FlowField field{{rect[0], rect[1]}, {rect[2], rect[3]}, width, height, {}};
    std::string error;
    if (!detail::validate_flow_grid(field, count, white_count, error)) return fail(error);
    field.cells.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) field.cells.push_back({cells[3 * i], cells[3 * i + 1], cells[3 * i + 2]});
    if (white_count) field.white_water.assign(white, white + white_count);
    return write_flow_file({path, length}, field, error) ? 1 : fail(error);
}

std::uint32_t water_flow_drops(JageWorld* world, std::uint64_t id, float* out, std::uint32_t capacity) {
    ecs::World* w = world_of(world);
    if (!w) return 0;
    const auto entity = ecs::Entity::from_id(id);
    const auto* water = w->alive(entity) ? w->get_read<Water>(entity) : nullptr;
    if (!water) return 0;
    const auto view = detail::placed_flow(*w, entity, *water);
    if (!view.data) return 0;
    const auto& drops = view.data->field.drops;
    if (out) for (std::size_t i = 0; i < drops.size() && i < capacity; ++i) {
        const auto& drop = drops[i];
        const core::Vec3d local{static_cast<double>(drop.foot.x) - view.shift.x, static_cast<double>(drop.foot.y) - view.shift.y,
                                static_cast<double>(drop.foot.z) - view.shift.z};
        const auto foot = core::geo::mul(core::geo::transpose(view.to_field), local);
        out[0] = static_cast<float>(foot.x);
        out[1] = static_cast<float>(foot.y);
        out[2] = static_cast<float>(foot.z);
        out[3] = drop.width;
        out[4] = drop.height;
        out[5] = drop.discharge;
        out += 6;
    }
    return static_cast<std::uint32_t>(drops.size());
}

std::int32_t water_clear_flow_field(JageWorld* world, std::uint64_t id) {
    ecs::World* w = world_of(world);
    const auto entity = ecs::Entity::from_id(id);
    if (!w || !w->alive(entity) || !w->get_read<Water>(entity)) return 0;
    clear_flow_field(*w, entity);
    return 1;
}

std::uint32_t water_falls(JageWorld* world, std::uint64_t river, float* out, std::uint64_t* pools, std::uint32_t capacity) {
    ecs::World* w = world_of(world);
    const std::shared_ptr<const RiverFalls> all = w != nullptr ? falls_of(*w, ecs::Entity::from_id(river)) : nullptr;
    if (all == nullptr) return 0;
    for (std::size_t k = 0; k < std::min<std::size_t>(capacity, all->falls.size()); ++k) {
        const Fall& f = all->falls[k];
        const double v[21] = {f.edge.x, f.edge.y, f.edge.z, f.landing.x, f.landing.y, f.landing.z, f.along.x, f.along.z, f.width, f.width_foot, f.height, f.seconds,
                              f.launch, f.impact, f.discharge, f.strands, f.foam, f.spray, f.mist, f.wet, static_cast<double>(f.pool)};
        for (std::size_t i = 0; out != nullptr && i < 21; ++i) out[21 * k + i] = static_cast<float>(v[i]);
        if (pools != nullptr) pools[k] = f.pool_body.id();
    }
    return static_cast<std::uint32_t>(all->falls.size());
}

float ocean_wave_height(JageWorld* world, std::uint64_t step, std::uint32_t base_hz) {
    ecs::World* w = world_of(world);
    if (w == nullptr || base_hz == 0) return 0;
    const OceanBinding b = ocean_at(*w, step, base_hz);
    return b.sampler ? b.sampler->significant_wave_height() : 0.0f;
}

std::int32_t weather_resolve(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::ResolvedWeather r = weather::resolve(*w, step, base_hz);
    const float v[10] = {r.wind_speed, r.wind_direction, r.gustiness, r.cloud_coverage, r.cloud_density, r.rain, r.fog_density, r.cirrus, r.lighting, r.blend};
    for (int i = 0; i < 10; ++i) out[i] = v[i];
    return r.present ? 1 : 0;
}

std::int32_t weather_resolve_at(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || point == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::ResolvedWeather r = weather::resolve(*w, step, base_hz, Vec3{point[0], point[1], point[2]});
    const float v[10] = {r.wind_speed, r.wind_direction, r.gustiness, r.cloud_coverage, r.cloud_density, r.rain, r.fog_density, r.cirrus, r.lighting, r.blend};
    for (int i = 0; i < 10; ++i) out[i] = v[i];
    return r.present ? 1 : 0;
}

// The fog layer (manual 38, "The fog layer"), a row of its own: weather_resolve keeps its ten floats, as the table's rule is append only.
std::int32_t weather_fog_layer(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::ResolvedWeather r = point != nullptr ? weather::resolve(*w, step, base_hz, Vec3{point[0], point[1], point[2]}) : weather::resolve(*w, step, base_hz);
    out[0] = r.fog_layer_density;
    out[1] = r.fog_layer_height;
    out[2] = r.fog_layer_albedo;
    return r.present ? 1 : 0;
}

// The cloud type (manual 38, "Cloud types"), a row of its own like the fog layer's.
std::int32_t weather_cloud_type(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::ResolvedWeather r = point != nullptr ? weather::resolve(*w, step, base_hz, Vec3{point[0], point[1], point[2]}) : weather::resolve(*w, step, base_hz);
    out[0] = r.cloud_type;
    return r.present ? 1 : 0;
}

// The clouds' heights (manual 38), the day's rise in them.
std::int32_t weather_cloud_heights(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || base_hz == 0) return 0;
    weather::ResolvedWeather r = point != nullptr ? weather::resolve(*w, step, base_hz, Vec3{point[0], point[1], point[2]}) : weather::resolve(*w, step, base_hz);
    if (const weather::Sky* sky = weather::find_sky(*w); sky != nullptr) weather::raise_clouds(r, {}, weather::cloud_day_share(weather::hours_at(*sky, step, base_hz)));
    const float v[13] = {r.cloud_altitude, r.cloud_altitude_above == weather::CloudHeight::Ground ? 1.0f : 0.0f, r.cloud_thickness, r.cloud_spread, r.cloud_terrain, r.cloud_peaks, r.cloud_day_rise,
                         r.second_coverage, r.second_density, r.second_altitude, r.second_thickness, r.second_type, r.cloud_form == weather::CloudForm::Field ? 1.0f : 0.0f};
    std::copy(std::begin(v), std::end(v), out);
    return r.present ? 1 : 0;
}

std::int32_t weather_cloud_over(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || point == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::CloudMoment m = weather::cloud_moment(*w, step, base_hz);
    const weather::CloudSky sky = m.sky();
    const schema::Vec3d at = weather::zone_position(*w, Vec3{point[0], point[1], point[2]});
    const weather::CloudOver first = weather::cloud_over(sky, at.x, at.z), second = m.weather.second_coverage > 0 ? weather::cloud_over(sky, at.x, at.z, 1) : weather::CloudOver{};
    const weather::CloudOver& c = first.cloud || !second.cloud ? first : second;
    const float v[5] = {c.base, c.top, c.coverage, c.gap, c.stands};
    std::copy(std::begin(v), std::end(v), out);
    return m.weather.present && c.cloud ? 1 : 0;
}

std::int32_t weather_cloud_land(JageWorld* world, double* out) {
    ecs::World* w = world_of(world);
    const std::shared_ptr<const weather::CloudGround> g = w != nullptr && out != nullptr ? weather::cloud_ground(*w) : nullptr;
    if (g == nullptr) return 0;
    const double v[5] = {static_cast<double>(g->highest), g->highest_at[0], g->highest_at[1], static_cast<double>(g->lowest), static_cast<double>(g->most_relief)};
    std::copy(std::begin(v), std::end(v), out);
    return 1;
}

void weather_wind(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || base_hz == 0) return;
    const Vec3 v = weather::wind_at(weather::resolve(*w, step, base_hz), static_cast<double>(step) / static_cast<double>(base_hz));
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
}

std::int32_t weather_wind_at(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || point == nullptr || out == nullptr || base_hz == 0) return 0;
    const weather::WindSample s = weather::wind_sample(*w, step, base_hz, Vec3{point[0], point[1], point[2]});
    const float v[5] = {s.velocity.x, s.velocity.y, s.velocity.z, s.share, s.exposure};
    for (int i = 0; i < 5; ++i) out[i] = v[i];
    return s.present ? 1 : 0;
}

float weather_gust_at(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, const float* point) {
    ecs::World* w = world_of(world);
    if (w == nullptr || point == nullptr || base_hz == 0) return 0;
    return weather::wind_sample(*w, step, base_hz, Vec3{point[0], point[1], point[2]}).gust;
}

std::int32_t sky_state(JageWorld* world, std::uint64_t step, std::uint32_t base_hz, float* out) {
    ecs::World* w = world_of(world);
    const weather::Sky* sky = w != nullptr ? weather::find_sky(*w) : nullptr;
    if (sky == nullptr || out == nullptr || base_hz == 0) return 0;
    const double hours = weather::hours_at(*sky, step, base_hz);
    const Vec3 sun = weather::sun_direction(*sky, hours), moon = weather::moon_direction(*sky, hours);
    const float v[7] = {static_cast<float>(hours), sun.x, sun.y, sun.z, moon.x, moon.y, moon.z};
    for (int i = 0; i < 7; ++i) out[i] = v[i];
    return 1;
}

std::int32_t sky_daylight(JageWorld* world, float* out) {
    ecs::World* w = world_of(world);
    const weather::Sky* sky = w != nullptr ? weather::find_sky(*w) : nullptr;
    if (sky == nullptr || out == nullptr) return 0;
    const weather::Daylight day = weather::daylight(*sky);
    out[0] = static_cast<float>(day.sunrise);
    out[1] = static_cast<float>(day.sunset);
    out[2] = static_cast<float>(day.noon_height);
    return day.state == weather::SolarDay::PolarDay ? 2 : day.state == weather::SolarDay::PolarNight ? 3 : 1;
}

void fill(JageApi& t) {
    t.water_sample = &water_sample;
    t.water_set_flow_field = &water_set_flow_field;
    t.water_clear_flow_field = &water_clear_flow_field;
    t.water_write_flow_file = &water_write_flow_file;
    t.water_flow_drops = &water_flow_drops;
    t.water_falls = &water_falls;
    t.ocean_wave_height = &ocean_wave_height;
    t.weather_resolve = &weather_resolve;
    t.weather_resolve_at = &weather_resolve_at;
    t.weather_wind = &weather_wind;
    t.weather_wind_at = &weather_wind_at;
    t.weather_gust_at = &weather_gust_at;
    t.sky_state = &sky_state;
    t.sky_daylight = &sky_daylight;
    t.weather_fog_layer = &weather_fog_layer;
    t.weather_cloud_type = &weather_cloud_type;
    t.weather_cloud_heights = &weather_cloud_heights;
    t.weather_cloud_over = &weather_cloud_over;
    t.weather_cloud_land = &weather_cloud_land;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::water
