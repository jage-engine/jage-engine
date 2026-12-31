// Gust fronts: the field, how a swinging thing answers it, and the lee and ridges of the ground (manual 38, "Gust fronts").
#include "jage/weather/gusts.hpp"
#include "jage/weather/gust_bounds.hpp"
#include "jage/weather/regions.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/geo.hpp"
#include "jage/scene/components.hpp"

namespace jage::weather {
namespace {
namespace dm = core::detmath;
constexpr double kPi = 3.14159265358979323846;

// gusts.slang holds the same numbers
constexpr double kHalfLife = 10.0;   // s, half the life of a layer
constexpr double kLull = 0.458;      // the share between the fronts: the mean over time and ground is 0.5
constexpr double kJitter = 0.2, kLead = 0.3, kTail = 0.66, kBow = 0.16;
constexpr double kNarrow = 0.42, kWide = 0.8;   // half a front's length across the wind
constexpr double kRagged = 0.018;
constexpr double kDip = 0.16;                   // how far the wind falls under the lull behind a front
constexpr double kRamp = 0.2;

std::uint32_t pcg(std::uint32_t v) noexcept {
    const std::uint32_t s = v * 747796405u + 2891336453u;
    const std::uint32_t w = ((s >> ((s >> 28) + 4u)) ^ s) * 277803737u;
    return (w >> 22) ^ w;
}
double part(std::uint32_t h, int shift, std::uint32_t bits) noexcept {
    const std::uint32_t mask = (1u << bits) - 1u;
    return static_cast<double>((h >> shift) & mask) / static_cast<double>(mask);
}
double smooth(double a, double b, double x) noexcept {
    const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

// the profile behind an edge as an oscillator of the reader's period answers it
struct Answer {
    double length, damping, swing, gain;
};
Answer answer_of(const GustField& f, GustReader reader) {
    const double own = f.speed * static_cast<double>(std::max(reader.period, 0.0f)) / (2.0 * kPi);
    const double length2 = own * own + f.rise * f.rise, length = std::sqrt(length2);
    const double damping = 1.0 - (1.0 - static_cast<double>(std::clamp(reader.damping, 0.05f, 0.95f))) * (own * own / length2);
    const double swing = std::sqrt(std::max(1.0 - damping * damping, 0.0)) / length;
    const double k = f.fall * length;
    return {length, damping, swing, f.peak / std::max(1.0 - 2.0 * damping * k + k * k, 1e-3)};
}
double profile(const GustField& f, const Answer& a, double behind) {
    const double tail = kTail * f.spacing;
    if (!(behind > 0) || behind >= tail) return 0;
    const double angle = a.swing * behind;
    const double sine = a.swing > 1e-6 ? dm::sin(angle) / a.swing : behind;
    const double raw = dm::exp(-f.fall * behind) - dm::exp(-a.damping * behind / a.length) * (dm::cos(angle) + (a.damping / a.length - f.fall) * sine);
    const double end = 1.0 - (behind / tail) * (behind / tail);
    const double dip = dm::sin(kPi * std::max(2.0 * behind / tail - 1.0, 0.0));
    return a.gain * raw * end * end - kDip * dip * dip;
}

double fronts(const GustField& f, double x, double z, const Answer& answer) {
    double sum = 0;
    for (const GustLayer& layer : f.layers) {
        if (!(layer.life > -1.0 && layer.life < 1.0)) continue;
        const double rx = x + f.origin_x - layer.carried_x, rz = z + f.origin_z - layer.carried_z;
        const double px = (rx * layer.cosine + rz * layer.sine) / f.spacing, pz = (rz * layer.cosine - rx * layer.sine) / f.spacing;
        if (!(std::fabs(px) < 1e15) || !(std::fabs(pz) < 1e15)) continue;
        const double cx = std::floor(px), cz = std::floor(pz);
        const double ax = f.towards_x * layer.cosine + f.towards_z * layer.sine, az = f.towards_z * layer.cosine - f.towards_x * layer.sine;
        for (int i = 0; i < 4; ++i) {
            const double ox = static_cast<double>(i & 1), oz = static_cast<double>(i >> 1);
            const auto hx = static_cast<std::uint32_t>(static_cast<std::int64_t>(cx + ox)), hz = static_cast<std::uint32_t>(static_cast<std::int64_t>(cz + oz));
            const std::uint32_t h = pcg(hx + pcg(hz + layer.seed));
            const double ex = (px - cx - ox - (part(h, 0, 6) - 0.5) * 2.0 * kJitter) * f.spacing, ez = (pz - cz - oz - (part(h, 6, 6) - 0.5) * 2.0 * kJitter) * f.spacing;
            const double half = (kNarrow + (kWide - kNarrow) * part(h, 12, 6)) * f.spacing;
            const double across = ex * az - ez * ax, side = (across / half) * (across / half);
            if (side >= 1.0) continue;
            const double along = kLead * f.spacing - (ex * ax + ez * az) - kBow * half * side;
            if (along <= 0 || along >= (kTail + 3.4 * kRagged) * f.spacing) continue;
            const double own = part(h, 24, 8), phase = own * 40.0, s = across / f.spacing, wave = dm::sin(11.0 * s + phase);
            const double edge = 1.7 + dm::sin(9.0 * s + phase + 1.3 * dm::sin(5.0 * s + 2.0 * phase)) + 0.7 * dm::sin(29.0 * s + 3.0 * phase + 1.7 * wave);
            const double behind = along - kRagged * f.spacing * edge;
            const double height = profile(f, answer, behind);
            if (height == 0) continue;
            const double born = -1.0 + 0.6 * own, turned = own * 7.13, dead = 1.0 - 0.6 * (turned - std::floor(turned));
            const double life = smooth(born, born + kRamp, layer.life) * (1.0 - smooth(dead - kRamp, dead, layer.life));
            const double streak = 0.93 + 0.07 * dm::sin(83.0 * s + phase + 2.2 * dm::sin(9.0 * behind / f.spacing + 17.0 * s));
            const double uneven = 0.78 + 0.22 * dm::sin(6.0 * s + 3.0 * phase + 1.2 * wave);
            sum += (1.0 - side) * (1.0 - side * side) * height * (0.55 + 0.45 * part(h, 18, 6)) * life * streak * uneven;
        }
    }
    return sum;
}
}  // namespace

GustPlace gust_place(ecs::World& world) {
    const scene::SceneOrigin* o = nullptr;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<scene::SceneOrigin>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks())
        if (v.count > 0 && o == nullptr) o = &v.get_read<scene::SceneOrigin>()[0];
    if (o == nullptr) return {};
    if (o->space == scene::WorldSpace::Flat) return {o->ecef.x, o->ecef.z};
    const core::Vec3d here{o->ecef.x, o->ecef.y, o->ecef.z}, authored{o->frame_ecef.x, o->frame_ecef.y, o->frame_ecef.z};
    if (here.x == authored.x && here.y == authored.y && here.z == authored.z) return {};
    if (!(core::geo::dot(here, here) > 0) || !(core::geo::dot(authored, authored) > 0) || !std::isfinite(core::geo::dot(here, here) + core::geo::dot(authored, authored))) return {};
    const core::geo::LocalFrame from = core::geo::enu_frame_at(here), to = core::geo::enu_frame_at(authored);
    const core::geo::Mat3d turn = core::geo::mul(core::geo::engine_rotation(to), core::geo::transpose(core::geo::engine_rotation(from)));
    const double c = turn.m[0] + turn.m[8], s = turn.m[6] - turn.m[2], length = std::sqrt(c * c + s * s);
    if (!(length > 1e-6)) return {};
    const core::Vec3d zero = core::geo::transfer(from, to, {});
    GustPlace p;
    p.cosine = c / length;
    p.sine = s / length;
    p.x = p.cosine * zero.x + p.sine * zero.z;
    p.z = p.cosine * zero.z - p.sine * zero.x;
    return p;
}

GustField gust_field(const ResolvedWeather& w, double seconds, const GustPlace& place, const WindWay& way) {
    GustField f;
    f.speed = static_cast<double>(w.wind_speed);
    f.gustiness = static_cast<double>(w.gustiness);
    f.spacing = std::clamp(static_cast<double>(w.gust_size), 2.0, 1000.0);
    if (!(f.speed > 0) || !(f.gustiness > 0) || !std::isfinite(seconds)) return f;
    f.active = true;
    f.origin_x = place.x;
    f.origin_z = place.z;
    const double a = static_cast<double>(w.wind_direction) * kPi / 180.0;
    f.towards_x = dm::sin(a);
    f.towards_z = dm::cos(a);
    f.fall = 1.0 / (f.spacing * std::clamp(0.14 + 0.006 * f.speed, 0.14, 0.25));
    f.rise = 0.012 * f.spacing;
    // the height of the bare profile at rise x fall, fitted to 0.3 percent over 0.03 to 0.3
    const double q = f.rise * f.fall;
    f.peak = 1.03394204 + q * (3.8843223 + q * (-4.66431092 + q * 6.07148376));
    const Vec3 own = wind_vector(w.wind_speed, w.wind_direction);
    // the way along the scene's axes, as `place` is
    const auto along = [&](const std::array<double, 2>& v) { return std::array<double, 2>{place.cosine * v[0] + place.sine * v[1], place.cosine * v[1] - place.sine * v[0]}; };
    const std::array<double, 2> gone = along(way.wind), pace = along(way.velocity);
    const double more_x = static_cast<double>(own.x) - pace[0], more_z = static_cast<double>(own.z) - pace[1];
    const double epoch = std::floor(seconds / kHalfLife);
    for (int i = 0; i < 2; ++i) {
        GustLayer& layer = f.layers[i];
        const double since = seconds - (epoch + i) * kHalfLife;
        layer.life = since / kHalfLife;
        layer.carried_x = gone[0] + more_x * since;
        layer.carried_z = gone[1] + more_z * since;
        layer.seed = pcg(static_cast<std::uint32_t>(static_cast<std::int64_t>(epoch) + i) + pcg(w.seed));
        const double turn = static_cast<double>(layer.seed) / 4294967296.0 * (0.5 * kPi);
        const double cosine = dm::cos(turn), sine = dm::sin(turn);
        layer.cosine = place.cosine * cosine + place.sine * sine;
        layer.sine = place.cosine * sine - place.sine * cosine;
    }
    return f;
}

float gust_share(const GustField& f, double x, double z, float exposure) {
    if (!f.active) return 0.5f;
    const double sum = std::min(fronts(f, x, z, answer_of(f, {})), 1.0);
    return static_cast<float>(std::clamp(static_cast<double>(exposure) * (kLull + (1.0 - kLull) * sum), 0.0, 1.0));
}

GustBounds gust_bounds(const GustField& f, GustReader reader, float exposure) {
    if (!f.active) return {};
    // kOver: where a shader's share stops; kSteep: the steepest rise of a profile, its gain over its length, over every period and wind
    constexpr double kOver = 1.5, kSteep = 0.6;
    const Answer a = answer_of(f, reader);
    const double open = static_cast<double>(std::max(exposure, 0.0f)) * 2.0 * f.gustiness;
    const double rise = kSteep * a.gain / a.length + (2.0 * kPi * kDip / kTail + kOver * 0.07 * 2.2 * 9.0) / f.spacing;
    const double change = f.speed * rise + kOver * 1.5 / (kRamp * kHalfLife);
    return {static_cast<float>(std::max(1.0 + open * (kLull + (1.0 - kLull) * kOver) - f.gustiness, 1.0)), static_cast<float>(open * (1.0 - kLull) * change)};
}

GustRows gust_rows(const GustField& now, const GustField& before, double origin_x, double origin_z) {
    GustRows b;
    if (!now.active) return b;
    b.wind[0] = static_cast<float>(now.towards_x); b.wind[1] = static_cast<float>(now.towards_z); b.wind[2] = static_cast<float>(now.speed); b.wind[3] = static_cast<float>(now.gustiness);
    b.shape[0] = static_cast<float>(1.0 / now.spacing); b.shape[1] = static_cast<float>(now.fall); b.shape[2] = static_cast<float>(now.rise); b.shape[3] = static_cast<float>(now.peak);
    for (std::size_t i = 0; i < 2; ++i) {
        const GustLayer& l = now.layers[i];
        const double x = origin_x + now.origin_x - l.carried_x, z = origin_z + now.origin_z - l.carried_z;
        const double at[2] = {(x * l.cosine + z * l.sine) / now.spacing, (z * l.cosine - x * l.sine) / now.spacing};
        for (std::size_t k = 0; k < 2; ++k) {
            const double cell = std::floor(at[k]);
            b.layer[i][k] = static_cast<float>(at[k] - cell);
            b.cells[i * 2 + k] = static_cast<std::int32_t>(static_cast<std::uint32_t>(static_cast<std::int64_t>(cell)));
        }
        b.layer[i][2] = static_cast<float>(l.cosine); b.layer[i][3] = static_cast<float>(l.sine);
        b.seeds[i] = l.seed;
        b.seeds[2 + i] = std::bit_cast<std::uint32_t>(static_cast<float>(l.life));
        for (const GustLayer& p : before.layers) {
            if (!before.active || p.seed != l.seed) continue;
            b.back[i] = static_cast<float>((l.carried_x - p.carried_x) * now.towards_x + (l.carried_z - p.carried_z) * now.towards_z);
            b.back[2 + i] = static_cast<float>(l.life - p.life);
        }
    }
    return b;
}

float gust_share(const GustRows& b, float x, float z, float exposure) {
    if (!(b.wind[3] > 0)) return 0.5f;
    GustField f;
    f.active = true;
    f.towards_x = static_cast<double>(b.wind[0]); f.towards_z = static_cast<double>(b.wind[1]); f.speed = static_cast<double>(b.wind[2]); f.gustiness = static_cast<double>(b.wind[3]);
    f.spacing = 1.0 / static_cast<double>(b.shape[0]); f.fall = static_cast<double>(b.shape[1]); f.rise = static_cast<double>(b.shape[2]); f.peak = static_cast<double>(b.shape[3]);
    for (std::size_t i = 0; i < 2; ++i) {
        GustLayer& l = f.layers[i];
        l.cosine = static_cast<double>(b.layer[i][2]); l.sine = static_cast<double>(b.layer[i][3]);
        l.life = static_cast<double>(std::bit_cast<float>(b.seeds[2 + i]));
        l.seed = b.seeds[i];
        // the origin's place in the lattice, taken back to metres
        const double px = (static_cast<double>(b.cells[i * 2]) + static_cast<double>(b.layer[i][0])) * f.spacing, pz = (static_cast<double>(b.cells[i * 2 + 1]) + static_cast<double>(b.layer[i][1])) * f.spacing;
        l.carried_x = -(px * l.cosine - pz * l.sine);
        l.carried_z = -(px * l.sine + pz * l.cosine);
    }
    return gust_share(f, static_cast<double>(x), static_cast<double>(z), exposure);
}

float gust_answer(const GustField& f, double x, double z, GustReader reader, float exposure) {
    if (!f.active) return 0.5f;
    const double sum = std::clamp(fronts(f, x, z, answer_of(f, reader)), -0.6, 1.5);
    return static_cast<float>(static_cast<double>(exposure) * (kLull + (1.0 - kLull) * sum));
}

Vec3 wind_of(const ResolvedWeather& w, float share) { return wind_vector(w.wind_speed * (1.0f + w.gustiness * (2.0f * share - 1.0f)), w.wind_direction); }

Vec3 wind_at(const ResolvedWeather& w, double seconds, Vec3 position, float exposure) {
    return wind_of(w, gust_share(gust_field(w, seconds), static_cast<double>(position.x), static_cast<double>(position.z), exposure));
}

WindSample wind_sample(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position, GustReader reader) {
    WindSample out;
    ecs::Entity holder{};
    const Weather* w = find_weather(world, &holder);
    if (w == nullptr) return out;
    out.present = true;
    const double seconds = static_cast<double>(step) / static_cast<double>(std::max<std::uint32_t>(1, base_hz));
    const double x = static_cast<double>(position.x), z = static_cast<double>(position.z);
    const GustPlace place = gust_place(world);
    const schema::Vec3d in_world = zone_position(world, position);
    // a zone's gusts are its own wind's, mixed by its weight as its values are
    const WindWay way = wind_way(*w, world.get_read<WeatherWay>(holder), seconds, base_hz);
    const auto share_in = [&](const ResolvedWeather& weather, float& exposure) {
        const GustField f = gust_field(weather, seconds, place, way);
        if (!f.active) return 0.5f;
        exposure = 1.0f + (ground_exposure(world, x, z, f.towards_x, f.towards_z) - 1.0f) * weather.gust_shelter;
        return reader.period > 0 ? std::clamp(gust_answer(f, x, z, reader, exposure), 0.0f, 1.0f) : gust_share(f, x, z, exposure);
    };
    ResolvedWeather here = resolve(*w, step, base_hz);
    float share = share_in(here, out.exposure);
    const std::vector<ResolvedZone> zones = zones_at(world, step, base_hz, false);
    for (const ResolvedZone& zone : zones) {
        const auto weight = static_cast<float>(zone_weight(zone, in_world.x, in_world.y, in_world.z));
        if (!(weight > 0)) continue;
        float exposure = 1;
        share += (share_in(zone.weather, exposure) - share) * weight;
        out.exposure += (exposure - out.exposure) * weight;
    }
    regions_at(world, position).apply(here);
    here = blend_zones_world(here, zones, in_world);
    out.share = share;
    out.gust = here.gustiness * share;
    out.velocity = wind_of(here, share);
    out.speed = here.wind_speed * (1.0f + here.gustiness * (2.0f * share - 1.0f));
    return out;
}

namespace {
constexpr std::uint32_t kTileNodes = 16;
constexpr std::size_t kMostTiles = 1024;
constexpr double kNode = static_cast<double>(kExposureNode);
struct WorldGround {
    std::uint64_t seen = 0, version = 1;
    double off_x = 0, off_z = 0;  // from the scene's coordinates to the lattice's, a Flat world's own
    std::unordered_map<std::uint64_t, std::vector<float>> tiles;
    std::vector<float> boxes;
};
std::mutex g_mutex;
std::unordered_map<std::uint64_t, WorldGround> g_grounds;
GroundSource g_source;

void release(ecs::World& world) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    g_grounds.erase(world.id());
}
[[maybe_unused]] const bool g_hooked = [] { ecs::on_world_destroy(&release); return true; }();

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept { return a >= 0 ? a / b : -((-a + b - 1) / b); }
std::uint64_t tile_key(std::int64_t tx, std::int64_t tz) noexcept { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(tx)) << 32 | static_cast<std::uint32_t>(tz); }

// the world's tiles brought up to its ground; null without static ground
WorldGround* ground_of(ecs::World& world) {
    if (g_source.present == nullptr || !g_source.present(world)) return nullptr;
    WorldGround& g = g_grounds[world.id()];
    const schema::Vec3d zero = zone_position(world, {});
    g.off_x = zero.x;
    g.off_z = zero.z;
    const std::uint64_t now = g_source.changes(world, g.seen, g.boxes);
    if (now == g.seen) return &g;
    g.seen = now;
    ++g.version;
    constexpr double tile = kNode * kTileNodes;
    for (auto it = g.tiles.begin(); it != g.tiles.end();) {
        const double x = static_cast<double>(static_cast<std::int32_t>(it->first >> 32)) * tile, z = static_cast<double>(static_cast<std::int32_t>(it->first & 0xFFFFFFFFu)) * tile;
        bool touched = false;
        for (std::size_t b = 0; b + 4 <= g.boxes.size() && !touched; b += 4)
            touched = static_cast<double>(g.boxes[b]) + g.off_x <= x + tile && static_cast<double>(g.boxes[b + 2]) + g.off_x >= x - kNode && static_cast<double>(g.boxes[b + 1]) + g.off_z <= z + tile && static_cast<double>(g.boxes[b + 3]) + g.off_z >= z - kNode;
        it = touched ? g.tiles.erase(it) : std::next(it);
    }
    return &g;
}
float node_height(ecs::World& world, WorldGround& g, std::int64_t nx, std::int64_t nz) {
    const std::int64_t tx = floor_div(nx, kTileNodes), tz = floor_div(nz, kTileNodes);
    const std::uint64_t key = tile_key(tx, tz);
    auto it = g.tiles.find(key);
    if (it == g.tiles.end()) {
        if (g.tiles.size() >= kMostTiles) g.tiles.clear();
        it = g.tiles.emplace(key, std::vector<float>(std::size_t{kTileNodes} * kTileNodes)).first;
        g_source.heights(world, (static_cast<double>(tx * kTileNodes) - 0.5) * kNode - g.off_x, (static_cast<double>(tz * kTileNodes) - 0.5) * kNode - g.off_z, kExposureNode, kTileNodes, it->second);
    }
    return it->second[static_cast<std::size_t>((nz - tz * kTileNodes) * kTileNodes + (nx - tx * kTileNodes))];
}
// the nodes of a rectangle and those the exposure looks at around it
constexpr std::int64_t kReach = 8;
struct Heights {
    std::int64_t x = 0, z = 0, side = 0;
    std::vector<float> nodes;
    [[nodiscard]] float node(std::int64_t nx, std::int64_t nz) const { return nodes[static_cast<std::size_t>((nz - z) * side + (nx - x))]; }
    // between the nodes; `other` where one has no ground
    [[nodiscard]] double at(double px, double pz, double other) const {
        const double fx = std::floor(px), fz = std::floor(pz);
        double sum = 0;
        for (int i = 0; i < 4; ++i) {
            const double wx = (i & 1) != 0 ? px - fx : 1.0 - (px - fx), wz = (i >> 1) != 0 ? pz - fz : 1.0 - (pz - fz);
            if (!(wx * wz > 0)) continue;
            const float h = node(static_cast<std::int64_t>(fx) + (i & 1), static_cast<std::int64_t>(fz) + (i >> 1));
            sum += wx * wz * (std::isnan(h) ? other : static_cast<double>(h));
        }
        return sum;
    }
};
Heights heights_of(ecs::World& world, WorldGround& g, std::int64_t nx, std::int64_t nz, std::int64_t side) {
    Heights h{nx - kReach, nz - kReach, side + 2 * kReach, {}};
    h.nodes.resize(static_cast<std::size_t>(h.side * h.side));
    for (std::int64_t k = 0; k < h.side; ++k)
        for (std::int64_t i = 0; i < h.side; ++i) h.nodes[static_cast<std::size_t>(k * h.side + i)] = node_height(world, g, h.x + i, h.z + k);
    return h;
}
double node_exposure(const Heights& g, std::int64_t nx, std::int64_t nz, double tx, double tz) {
    const float own = g.node(nx, nz);
    if (std::isnan(own)) return 1.0;
    const double h = static_cast<double>(own), x = static_cast<double>(nx), z = static_cast<double>(nz);
    const auto along = [&](double metres) { return g.at(x + tx * metres / kNode, z + tz * metres / kNode, h); };
    double lee = 0;
    for (const double reach : {14.0, 34.0, 80.0}) lee = std::max(lee, smooth(0.08, 0.45, (along(-reach) - h) / reach));
    const double ridge = smooth(0.03, 0.25, (h - 0.5 * (along(-40.0) + along(40.0))) / 40.0);
    return (1.0 + (static_cast<double>(kExposureRidge) - 1.0) * ridge) * (1.0 - (1.0 - static_cast<double>(kExposureLee)) * lee);
}
}  // namespace

void set_ground_source(const GroundSource& source) noexcept { g_source = source; }

float ground_exposure(ecs::World& world, double x, double z, double towards_x, double towards_z) {
    if (!(std::fabs(x) < 1e9) || !(std::fabs(z) < 1e9)) return 1.0f;
    const std::lock_guard<std::mutex> lock(g_mutex);
    WorldGround* const g = ground_of(world);
    if (g == nullptr) return 1.0f;
    const double px = (x + g->off_x) / kNode, pz = (z + g->off_z) / kNode, fx = std::floor(px), fz = std::floor(pz);
    const auto nx = static_cast<std::int64_t>(fx), nz = static_cast<std::int64_t>(fz);
    const Heights heights = heights_of(world, *g, nx, nz, 2);
    double sum = 0;
    for (int i = 0; i < 4; ++i) {
        const double wx = (i & 1) != 0 ? px - fx : 1.0 - (px - fx), wz = (i >> 1) != 0 ? pz - fz : 1.0 - (pz - fz);
        sum += wx * wz * node_exposure(heights, nx + (i & 1), nz + (i >> 1), towards_x, towards_z);
    }
    return static_cast<float>(sum);
}

void ground_exposures(ecs::World& world, std::int64_t node_x, std::int64_t node_z, std::uint32_t side, double towards_x, double towards_z, std::span<float> out) {
    if (out.size() < std::size_t{side} * side) return;
    const std::lock_guard<std::mutex> lock(g_mutex);
    WorldGround* const g = ground_of(world);
    if (g == nullptr) { std::fill(out.begin(), out.end(), 1.0f); return; }
    const Heights heights = heights_of(world, *g, node_x, node_z, side);
    for (std::uint32_t k = 0; k < side; ++k)
        for (std::uint32_t i = 0; i < side; ++i) out[std::size_t{k} * side + i] = static_cast<float>(node_exposure(heights, node_x + i, node_z + k, towards_x, towards_z));
}

std::uint64_t ground_version(ecs::World& world) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    const WorldGround* const g = ground_of(world);
    return g != nullptr ? g->version : 0;
}

}  // namespace jage::weather
