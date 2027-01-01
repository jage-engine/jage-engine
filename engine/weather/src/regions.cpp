#include "jage/weather/regions.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"

using EnvironmentRegion = jage::weather::EnvironmentRegion;
JAGE_COMPONENT_IMPL(EnvironmentRegion, 1) {
    b.doc("A camera environment inside the world XZ polygon of this entity's closed, straight Spline (manual 38).");
    JAGE_FIELD(blend).range(0, 1000000).doc("Width in metres centred on an edge. Zero gives a hard edge.");
    JAGE_FIELD(priority).range(-1000, 1000).doc("Higher priorities cover lower ones. The higher entity id wins a tie.");
    JAGE_FIELD(min_y).range(-1e7, 1e7).doc("Lower height in metres from the entity. Equal heights leave the region unbounded.");
    JAGE_FIELD(max_y).range(-1e7, 1e7).doc("Upper height in metres from the entity.");
    JAGE_FIELD(time_of_day).range(0, 24).doc("Local hour at step zero. The world clock advances it.");
    JAGE_FIELD(sun_azimuth).range(-360, 360).doc("Rotation of the sun arc in degrees.");
    JAGE_FIELD(sun_peak_elevation).range(0, 90).doc("Noon elevation in degrees.");
    JAGE_FIELD(turbidity).range(0, 20).doc("Aerosol density multiplier.");
    JAGE_FIELD(rayleigh).range(0, 10).doc("Air scattering multiplier.");
    JAGE_FIELD(ozone).range(0, 10).doc("Ozone absorption multiplier.");
    JAGE_FIELD(aerosol_tint).doc("Linear scattering tint of the haze.");
    JAGE_FIELD(cloud_coverage).range(0, 1).doc("Share of the sky covered by clouds.");
    JAGE_FIELD(cloud_density).range(0, 1).doc("Density of the clouds.");
    JAGE_FIELD(fog_density).range(0, 0.1).doc("Haze extinction per metre at sea level.");
    JAGE_FIELD(fog_layer_density).range(0, 0.1).doc("Low fog extinction per metre at sea level or at the viewer.");
    JAGE_FIELD(fog_layer_height).range(1, 5000).doc("Scale height of the low fog in metres.");
    JAGE_FIELD(fog_layer_at_viewer).doc("Measure the low fog at the camera height clamped to 0 through 600 metres.");
    JAGE_FIELD(sun_light_scale).range(0, 4).doc("Multiplier on direct sunlight.");
    JAGE_FIELD(ambient_scale).range(0, 4).doc("Multiplier on the scene's ambient intensity.");
    JAGE_FIELD(shadow_scale).range(0, 1).doc("Multiplier on the sun's shadow strength.");
    JAGE_FIELD(sun_tint).doc("Linear colour multiplier for the directional sun.");
    JAGE_FIELD(exposure).range(-16, 16).doc("Stops added to the blended post exposure.");
    JAGE_FIELD(profile).doc("The post family, a volume profile asset.");
    JAGE_FIELD(cloud_altitude).range(-1, 20000).doc("Height of the clouds' base in metres. Below zero the weather's stays.");
    JAGE_FIELD(cloud_terrain).range(-1, 1).doc("How far mountains gather and hold the clouds. Below zero the weather's stays.");
    JAGE_FIELD(cloud_peaks).range(-1, 1).doc("Share of the mountains' height that stands in cloud. Below zero the weather's stays.");
}

namespace jage::weather {
void link_region_component() noexcept {}

namespace {

ecs::Query region_query(ecs::World& world) {
    return ecs::Query(world, ecs::QueryDesc{{ecs::type_id<EnvironmentRegion>(), ecs::type_id<spline::Spline>()}, {}, {}, {}, false});
}

constexpr double wide(float value) { return static_cast<double>(value); }

double band(double signed_distance, double width) {
    if (width <= 0) return signed_distance >= 0 ? 1 : 0;
    const double t = std::clamp(signed_distance / width + 0.5, 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

struct Point { double x, z; };

// Project relative to the camera before accumulating area and distances.
double polygon_weight(std::span<const Vec3> points, const scene::Mat4& m, Vec3 eye, double blend) {
    if (points.size() < 3) return 0;
    const auto project = [&](Vec3 p) {
        const auto axis = [&](int i, float camera) {
            return wide(p.x) * wide(m.m[i]) + wide(p.y) * wide(m.m[i + 4]) + wide(p.z) * wide(m.m[i + 8])
                   + (wide(m.m[i + 12]) - wide(camera));
        };
        return Point{axis(0, eye.x), axis(2, eye.z)};
    };
    Point a = project(points.back()), lo = a, hi = a;
    double area = 0, nearest = std::numeric_limits<double>::infinity();
    bool inside = false;
    for (Vec3 point : points) {
        const Point b = project(point);
        if (!std::isfinite(b.x) || !std::isfinite(b.z)) return 0;
        lo.x = std::min(lo.x, b.x); lo.z = std::min(lo.z, b.z);
        hi.x = std::max(hi.x, b.x); hi.z = std::max(hi.z, b.z);
        area += a.x * b.z - b.x * a.z;
        const double dx = b.x - a.x, dz = b.z - a.z;
        const double length2 = dx * dx + dz * dz;
        if (length2 == 0) return 0;
        const double t = std::clamp(-(a.x * dx + a.z * dz) / length2, 0.0, 1.0);
        const double ex = a.x + t * dx, ez = a.z + t * dz;
        nearest = std::min(nearest, ex * ex + ez * ez);
        if ((a.z > 0) != (b.z > 0) && a.x > dx * a.z / dz) inside = !inside;
        a = b;
    }
    if (std::abs(area) <= 2e-10) return 0;
    const double width = std::min(blend, 0.25 * std::min(hi.x - lo.x, hi.z - lo.z));
    return band((inside ? 1 : -1) * std::sqrt(nearest), width);
}

float mix(float a, float b, double t) {
    return static_cast<float>((1 - t) * wide(a) + t * wide(b));
}

Color mix(Color a, Color b, double t) {
    return {mix(a.r, b.r, t), mix(a.g, b.g, t), mix(a.b, b.b, t), 1};
}

float arc(float a, float b, double t, double period) {
    const double d = wide(b) - wide(a);
    const double v = wide(a) + t * (d - period * std::floor(d / period + 0.5));
    return static_cast<float>(v - period * std::floor(v / period));
}

template <class F> void compose(const RegionBlend& regions, F apply) {
    double sum = 1 - regions.coverage;
    for (const RegionLayer& layer : regions.layers) {
        sum += layer.weight;
        if (layer.weight > 0) apply(layer.look, layer.weight / sum);
    }
}
}  // namespace

bool has_regions(ecs::World& world) { return region_query(world).any(); }

bool valid_polygon(std::span<const Vec3> points) {
    if (points.size() < 3) return false;
    double area = 0;
    Vec3 a = points.back();
    for (const Vec3 b : points) {
        if (!std::isfinite(b.x) || !std::isfinite(b.z) || (a.x == b.x && a.z == b.z)) return false;
        area += wide(a.x) * wide(b.z) - wide(b.x) * wide(a.z);
        a = b;
    }
    return std::abs(area) > 2e-10;
}

RegionBlend regions_at(ecs::World& world, Vec3 position) {
    JAGE_PROFILE_ZONE("weather.regions", "weather");
    RegionBlend result;
    result.viewer_height = std::clamp(position.y, 0.0f, 600.0f);
    auto query = region_query(world);
    for (ecs::ChunkView& chunk : query.chunks()) {
        const auto looks = chunk.get_read<EnvironmentRegion>();
        const auto splines = chunk.get_read<spline::Spline>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (!chunk.enabled(i)) continue;
            const auto& shape = splines[i];
            const auto& look = looks[i];
            if (!shape.closed || shape.tension != 0 || shape.points.size() < 3 || !(look.blend >= 0) || look.min_y > look.max_y) continue;
            result.present = true;
            const auto entity = chunk.entities()[i];
            const auto m = scene::transforms_scheduled(world) ? scene::world_of(world, entity) : scene::world_matrix(world, entity);
            double weight = 1;
            if (look.max_y > look.min_y) {
                const double y = wide(position.y) - wide(m.m[13]);
                weight = band(std::min(y - wide(look.min_y), wide(look.max_y) - y), std::min(wide(look.blend), (wide(look.max_y) - wide(look.min_y)) * 0.25));
            }
            if (weight > 0) weight *= polygon_weight({shape.points.data(), shape.points.size()}, m, position, wide(look.blend));
            if (weight > 0) result.layers.push_back({entity, look, weight});
        }
    }
    std::sort(result.layers.begin(), result.layers.end(), [](const RegionLayer& a, const RegionLayer& b) {
        return a.look.priority != b.look.priority ? a.look.priority < b.look.priority : a.entity.id() < b.entity.id();
    });
    // Preserve total coverage where two half-weight edges meet.
    double remaining = 1, covered = 0;
    for (auto it = result.layers.rbegin(); it != result.layers.rend(); ++it) {
        const double alpha = it->weight;
        result.coverage = std::min(1.0, result.coverage + alpha);
        it->weight *= remaining;
        covered += it->weight;
        remaining *= 1 - alpha;
    }
    for (RegionLayer& layer : result.layers) layer.weight *= result.coverage / covered;
    compose(result, [&](const EnvironmentRegion& r, double t) {
        result.ambient_scale = mix(result.ambient_scale, r.ambient_scale, t);
        result.shadow_scale = mix(result.shadow_scale, r.shadow_scale, t);
        result.sun_tint = mix(result.sun_tint, r.sun_tint, t);
        result.exposure = mix(result.exposure, r.exposure, t);
    });
    return result;
}

RegionBlend RegionBlend::quantized() const {
    RegionBlend r = *this;
    r.stepped = true;
    constexpr double steps = kTransitionSteps;
    double sum = 0, shown = 0;
    for (RegionLayer& layer : r.layers) {
        sum += layer.weight;
        const double stair = std::floor(sum * steps + 0.5) / steps;
        layer.weight = stair - shown;
        shown = stair;
    }
    r.coverage = shown;
    return r;
}

void RegionBlend::apply(Sky& sky) const {
    compose(*this, [&](const EnvironmentRegion& r, double t) {
        sky.time_of_day = arc(sky.time_of_day, r.time_of_day, t, 24);
        if (!sky.sun_by_location) {
            sky.sun_azimuth = arc(sky.sun_azimuth, r.sun_azimuth, t, 360);
            sky.sun_peak_elevation = mix(sky.sun_peak_elevation, r.sun_peak_elevation, t);
        }
        sky.turbidity = mix(sky.turbidity, r.turbidity, t);
        sky.rayleigh = mix(sky.rayleigh, r.rayleigh, t);
        sky.ozone = mix(sky.ozone, r.ozone, t);
        sky.aerosol_tint = mix(sky.aerosol_tint, r.aerosol_tint, t);
    });
}

void RegionBlend::apply(ResolvedWeather& w) const {
    if (!present) return;
    if (!w.present) w = resolve(Weather{}, 0, 1);
    float at_viewer = 0;
    compose(*this, [&](const EnvironmentRegion& r, double t) {
        w.cloud_coverage = mix(w.cloud_coverage, r.cloud_coverage, t);
        w.cloud_density = mix(w.cloud_density, r.cloud_density, t);
        w.fog_density = mix(w.fog_density, r.fog_density, t);
        w.fog_layer_density = mix(w.fog_layer_density, r.fog_layer_at_viewer ? 0 : r.fog_layer_density, t);
        at_viewer = mix(at_viewer, r.fog_layer_at_viewer ? r.fog_layer_density : 0, t);
        w.fog_layer_height = mix(w.fog_layer_height, r.fog_layer_height, t);
        w.sun_light_scale = mix(w.sun_light_scale, r.sun_light_scale, t);
        if (r.cloud_altitude >= 0) w.cloud_altitude = mix(w.cloud_altitude, r.cloud_altitude, t);
        if (r.cloud_terrain >= 0) w.cloud_terrain = mix(w.cloud_terrain, r.cloud_terrain, t);
        if (r.cloud_peaks >= 0) w.cloud_peaks = mix(w.cloud_peaks, r.cloud_peaks, t);
    });
    if (at_viewer > 0) {
        double heights = wide(viewer_height) / std::max(1.0, wide(w.fog_layer_height));
        if (stepped) heights = std::floor(heights * 8 + 0.5) / 8;
        w.fog_layer_density += static_cast<float>(wide(at_viewer) * core::detmath::exp(std::min(16.0, heights)));
    }
    w.lighting = cloud_lighting(w);
}

}  // namespace jage::weather
