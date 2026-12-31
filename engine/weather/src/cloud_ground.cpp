// The land under the clouds (manual 38): the lattice of a terrain, its map for a wind, and the height of the clouds.
#include "jage/weather/cloud_ground.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <unordered_map>

#include "cloud_domes.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::weather {
namespace {
namespace dm = core::detmath;

float unit01(float v) { return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f; }
float lerpf(float a, float b, float t) { return a + (b - a) * t; }
float smooth(float from, float to, float x) {
    const float t = unit01((x - from) / (to - from));
    return t * t * (3.0f - 2.0f * t);
}
std::uint8_t byte_of(float v) { return static_cast<std::uint8_t>(unit01(v) * 255.0f + 0.5f); }

constexpr double kSmooth = 600.0;         // m, half the window the ground is smoothed over, twice
constexpr double kAround = 3000.0;        // m, how far the valley and the summits of a place are looked for
constexpr double kSummit = 500.0;         // m a summit is the highest ground in
constexpr double kRing = 500.0;           // m round a summit where its rise is measured
constexpr float kReliefFrom = CloudGround::kReliefFrom, kReliefFull = 700.0f;  // m of relief between which the land takes hold
constexpr float kLiftGain = 2.2f, kLiftWind = 3.0f;          // a slope's lift, and the m/s that give half of it
constexpr float kGatherHigh = 0.22f, kGatherLift = 0.15f, kGatherLow = 0.35f;  // the cover that high ground and lift add, the height that adds none
constexpr float kLiftBase = 0.06f, kReliefSpread = 0.18f;    // shares of the relief: the base over a lifting slope, the spread between neighbours
constexpr float kFree = 1000.0f;          // m over the summits from which on the set base stands free of them
constexpr float kPull = 0.1f;             // the share of peaks at which the pull is whole
constexpr float kWithheld = 2200.0f;      // m the standing clouds' outlines draw back by before they are gone
constexpr float kBreath[2] = {1900.0f, 1750.0f};  // m of that with the air that comes past at a share of peaks of 0, and what the whole share takes off
constexpr float kDeckOver = 250.0f;       // m a closed deck reaches over the summits it hangs at
constexpr float kCapOver = 160.0f;        // m a standing cloud's base lies over the place's at most
constexpr float kStandsWide = 1.6f;       // of the height that covers its summit, a standing cloud's most by its width alone
constexpr float kMeetBlend = 150.0f, kMeetBase = 900.0f;  // clouds.cpp's kDomeBlend, and the wider one of the bases, so none has a kink

// the cover the land adds or takes, of 1: high ground and lifted air gather, the middle of a valley and the lee lose
float gathered(float height, float lift) { return kGatherHigh * (height - kGatherLow) + kGatherLift * lift; }
static_assert(kGatherHigh * (1.0f - kGatherLow) + kGatherLift <= CloudGroundMap::kGatherMost);

// each line of a lattice through `fn(line, in, out)`, along x and then along z
template <typename Fn>
void by_lines(std::vector<float>& a, std::uint32_t w, std::uint32_t d, const char* name, const Fn& fn) {
    std::vector<float> turned(a.size());
    jobs::Counter rows;
    jobs::parallel_for(jobs::ParallelForDesc{name, "weather", d, 0, [&](std::size_t b, std::size_t e) {
        std::vector<float> in(w), out(w);
        for (std::size_t z = b; z < e; ++z) {
            std::copy_n(&a[z * w], w, in.begin());
            fn(in, out);
            for (std::uint32_t x = 0; x < w; ++x) turned[static_cast<std::size_t>(x) * d + z] = out[x];
        }
    }, &rows});
    jobs::wait(rows);
    jobs::Counter columns;
    jobs::parallel_for(jobs::ParallelForDesc{name, "weather", w, 0, [&](std::size_t b, std::size_t e) {
        std::vector<float> in(d), out(d);
        for (std::size_t x = b; x < e; ++x) {
            std::copy_n(&turned[x * d], d, in.begin());
            fn(in, out);
            for (std::uint32_t z = 0; z < d; ++z) a[static_cast<std::size_t>(z) * w + x] = out[z];
        }
    }, &columns});
    jobs::wait(columns);
}
// the mean over `n` texels to each side, the edge's value beyond it
void blurred(std::vector<float>& a, std::uint32_t w, std::uint32_t d, int n) {
    by_lines(a, w, d, "weather.ground_blur", [n](const std::vector<float>& in, std::vector<float>& out) {
        const int last = static_cast<int>(in.size()) - 1;
        const auto at = [&](int i) { return static_cast<double>(in[static_cast<std::size_t>(std::clamp(i, 0, last))]); };
        double sum = 0;
        for (int i = -n; i <= n; ++i) sum += at(i);
        for (int i = 0; i <= last; ++i) {
            out[static_cast<std::size_t>(i)] = static_cast<float>(sum / (2 * n + 1));
            sum += at(i + n + 1) - at(i - n);
        }
    });
}
template <typename Pick>
void extreme(std::vector<float>& a, std::uint32_t w, std::uint32_t d, int n, const Pick& pick) {
    by_lines(a, w, d, "weather.ground_range", [n, &pick](const std::vector<float>& in, std::vector<float>& out) {
        const int count = static_cast<int>(in.size());
        for (int i = 0; i < count; ++i) {
            float v = in[static_cast<std::size_t>(i)];
            for (int k = std::max(0, i - n); k <= std::min(count - 1, i + n); ++k) v = pick(v, in[static_cast<std::size_t>(k)]);
            out[static_cast<std::size_t>(i)] = v;
        }
    });
}
int texels_of(double metres, double texel) { return std::max(1, static_cast<int>(metres / texel + 0.5)); }
}  // namespace

std::shared_ptr<const CloudGround> build_cloud_ground(const GroundHeights& in) {
    if (in.width < 2 || in.depth < 2 || !(in.step > 0) || !in.row) return nullptr;
    auto g = std::make_shared<CloudGround>();
    const double size[2] = {in.step * (in.width - 1), in.step * (in.depth - 1)};
    const double most = std::max(size[0], size[1]) + 2 * CloudGround::kMargin;
    g->texel = CloudGround::kTexel * std::max(1.0, std::ceil(most / (CloudGround::kTexel * CloudGround::kMost)));
    const auto texels = [&](double s) { return static_cast<std::uint32_t>(std::min(std::ceil((s + 2 * CloudGround::kMargin) / g->texel), static_cast<double>(CloudGround::kMost))); };
    g->width = texels(size[0]);
    g->depth = texels(size[1]);
    g->x = in.x - CloudGround::kMargin;
    g->z = in.z - CloudGround::kMargin;
    for (int k = 0; k < 2; ++k) {
        g->half[k] = 0.5 * size[k];
        g->centre[k] = (k == 0 ? in.x : in.z) + g->half[k];
    }
    g->key = in.key;
    const std::uint32_t w = g->width, d = g->depth;
    const std::size_t count = static_cast<std::size_t>(w) * d;
    // the samples of a texel's square, the nearest ones beside the terrain and where the samples lie further apart than the texels
    const auto range = [&](std::uint32_t t, std::uint32_t samples) {
        const double from = (t * g->texel - CloudGround::kMargin) / in.step, to = ((t + 1) * g->texel - CloudGround::kMargin) / in.step;
        const double last = samples - 1, mid = std::clamp(std::floor(0.5 * (from + to) + 0.5), 0.0, last);
        const double a = std::clamp(std::ceil(from), 0.0, last), b = std::clamp(std::ceil(to) - 1.0, 0.0, last);
        return b >= a && from <= last && to > 0 ? std::array<std::uint32_t, 2>{static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b)}
                                                : std::array<std::uint32_t, 2>{static_cast<std::uint32_t>(mid), static_cast<std::uint32_t>(mid)};
    };
    std::vector<float> mean(count), top(count);
    struct Edge { float low, high; double at[2]; };
    std::vector<Edge> edges(d);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.ground", "weather", d, 1, [&](std::size_t b, std::size_t e) {
        std::vector<float> line(in.width);
        std::vector<double> sums(w);
        for (std::size_t z = b; z < e; ++z) {
            const std::array<std::uint32_t, 2> rows = range(static_cast<std::uint32_t>(z), in.depth);
            std::fill(sums.begin(), sums.end(), 0.0);
            Edge& edge = edges[z];
            edge = {1e9f, -1e9f, {0, 0}};
            float* tops = &top[z * w];
            std::fill_n(tops, w, -1e9f);
            for (std::uint32_t r = rows[0]; r <= rows[1]; ++r) {
                in.row(r, line);
                for (std::uint32_t x = 0; x < w; ++x) {
                    const std::array<std::uint32_t, 2> cols = range(x, in.width);
                    double sum = 0;
                    for (std::uint32_t c = cols[0]; c <= cols[1]; ++c) {
                        const float h = line[c];
                        sum += static_cast<double>(h);
                        tops[x] = std::max(tops[x], h);
                        edge.low = std::min(edge.low, h);
                        if (h > edge.high) edge = {edge.low, h, {in.x + c * in.step, in.z + r * in.step}};
                    }
                    sums[x] += sum / (cols[1] - cols[0] + 1);
                }
            }
            for (std::uint32_t x = 0; x < w; ++x) mean[z * w + x] = static_cast<float>(sums[x] / (rows[1] - rows[0] + 1));
        }
    }, &done});
    jobs::wait(done);
    Edge whole{1e9f, -1e9f, {0, 0}};
    for (const Edge& e : edges) {
        whole.low = std::min(whole.low, e.low);
        if (e.high > whole.high) whole = {whole.low, e.high, {e.at[0], e.at[1]}};
    }
    g->lowest = whole.low;
    g->highest = whole.high;
    g->highest_at[0] = whole.at[0];
    g->highest_at[1] = whole.at[1];

    const int smooth_n = texels_of(kSmooth, g->texel), around = texels_of(kAround, g->texel);
    g->ground = mean;
    blurred(g->ground, w, d, smooth_n);
    g->valley = g->ground;
    blurred(g->ground, w, d, smooth_n);
    // the valley line is the low ground of the surroundings, the summits' line their highest samples, both as smooth as they are wide
    extreme(g->valley, w, d, around, [](float a, float b) { return std::min(a, b); });
    std::vector<float> summits = top;
    extreme(summits, w, d, around, [](float a, float b) { return std::max(a, b); });
    for (std::vector<float>* a : {&g->valley, &summits}) {
        blurred(*a, w, d, around / 2);
        blurred(*a, w, d, around / 2);
    }
    g->relief.resize(count);
    g->valley_low = 1e9f;
    g->valley_high = -1e9f;
    for (std::size_t i = 0; i < count; ++i) {
        g->relief[i] = std::max(summits[i] - g->valley[i], 0.0f);
        g->most_relief = std::max(g->most_relief, g->relief[i]);
        g->valley_low = std::min(g->valley_low, g->valley[i]);
        g->valley_high = std::max(g->valley_high, g->valley[i]);
    }
    g->valley_of.fill({1e9f, -1e9f});
    for (std::size_t i = 0; i < count && g->most_relief > 0.0f; ++i) {
        std::array<float, 2>& v = g->valley_of[std::min(static_cast<std::size_t>(g->relief[i] / g->most_relief * CloudGround::kReliefs), static_cast<std::size_t>(CloudGround::kReliefs - 1))];
        v = {std::min(v[0], g->valley[i]), std::max(v[1], g->valley[i])};
    }

    // a summit: the highest texel of its surroundings, in the upper part of the relief there
    const int about = texels_of(kSummit, g->texel), ring = texels_of(kRing, g->texel);
    std::vector<float> highest = top;
    extreme(highest, w, d, about, [](float a, float b) { return std::max(a, b); });
    const auto inside = [&](double x, double z) { return std::abs(x - g->centre[0]) < g->half[0] && std::abs(z - g->centre[1]) < g->half[1]; };
    for (std::uint32_t z = 0; z < d; ++z)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(z) * w + x;
            const double px = g->x + (x + 0.5) * g->texel, pz = g->z + (z + 0.5) * g->texel;
            if (top[i] < highest[i] || g->relief[i] <= kReliefFrom || top[i] < g->valley[i] + 0.55f * g->relief[i] || !inside(px, pz)) continue;
            // of equal texels beside each other the first one is the summit
            bool first = true;
            for (int k = 1; k <= about && first; ++k) first = (x < static_cast<std::uint32_t>(k) || top[i - static_cast<std::size_t>(k)] < top[i]) && (z < static_cast<std::uint32_t>(k) || top[i - static_cast<std::size_t>(k) * w] < top[i]);
            if (!first) continue;
            double sum = 0;
            for (int k = 0; k < 8; ++k) {
                static constexpr int kDir[8][2] = {{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}};
                const int reach = k % 2 == 0 ? ring : std::max(1, (ring * 7 + 5) / 10);
                const int sx = std::clamp(static_cast<int>(x) + kDir[k][0] * reach, 0, static_cast<int>(w) - 1), sz = std::clamp(static_cast<int>(z) + kDir[k][1] * reach, 0, static_cast<int>(d) - 1);
                sum += static_cast<double>(mean[static_cast<std::size_t>(sz) * w + static_cast<std::size_t>(sx)]);
            }
            const auto lot = detail::mix32(static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::floor(px / 16.0))) * 0x9e3779b1u ^ detail::mix32(static_cast<std::uint32_t>(core::saturate_cast<std::int64_t>(std::floor(pz / 16.0)))));
            g->summits.push_back({px, pz, top[i], top[i] - static_cast<float>(sum / 8.0), lot});
        }
    return g;
}

std::array<std::int32_t, 2> cloud_ground_wind(float wind_speed, float wind_direction) {
    const double turns = static_cast<double>(wind_direction) / 360.0, part = turns - std::floor(turns);
    return {core::saturate_cast<std::int32_t>(std::floor(part * CloudGroundMap::kTurns + 0.5)) % CloudGroundMap::kTurns,
            core::saturate_cast<std::int32_t>(std::floor(std::clamp(static_cast<double>(wind_speed), 0.0, 200.0) * static_cast<double>(CloudGroundMap::kPaces) + 0.5))};
}

namespace {
// the clouds at the summits, their places from the lattice's corner; a dome's level is its base in metres
void standing_clouds(CloudGroundMap& s, const CloudGround& g, float speed, const float (&along)[2]) {
    for (const CloudGround::Summit& m : g.summits) {
        const auto x = static_cast<float>(m.x - g.x), z = static_cast<float>(m.z - g.z);
        const auto draw = [&, h = m.lot]() mutable { return detail::unit(h = detail::mix32(h + 0x9e3779b9u)); };
        auto u = draw;
        // the outline draws back by the summit's own lot, so more cover puts more of them into cloud
        const float back = 500.0f * u();
        const auto add = [&](float down, float side, float radius, float base, float high) {
            s.standing.push_back({x + along[0] * down - along[1] * side, z + along[1] * down + along[0] * side, back - radius, std::min(high / std::max(radius - back, 0.4f * radius), WeatherMap::kSteepest), base});
        };
        struct Part { float down, side, radius, base, high; };
        // a cap: a flat wide dome over the summit with one on each side across the wind
        auto c = u;
        const float radius = std::clamp(1.5f * m.rise + 250.0f, 450.0f, 1000.0f) * (0.85f + 0.3f * c()), sunk = (0.4f + 0.25f * c()) * std::clamp(m.rise, 150.0f, 600.0f);
        const float base = m.height - sunk, high = sunk + 130.0f + 200.0f * c();
        std::array<Part, 3> cap{Part{0.1f * radius, 0.0f, radius, base, high}, {}, {}};
        for (std::size_t k = 1; k < 3; ++k) {
            const float down = (0.1f + 0.3f * c()) * radius, side = (k == 1 ? -1.0f : 1.0f) * (0.6f + 0.25f * c()) * radius, wide = (0.55f + 0.2f * c()) * radius;
            cap[k] = {down, side, wide, base, (0.55f + 0.25f * c()) * high};
        }
        // on a sharp summit most caps turn into a banner as the wind freshens: down the wind, each part smaller and a little higher
        const float blown = m.rise > 0.75f * static_cast<float>(kRing) && u() < 0.6f ? smooth(5.0f, 9.0f, speed) : 0.0f;
        if (blown <= 0.0f) {
            for (const Part& p : cap) add(p.down, p.side, p.radius, p.base, p.high);
            ++s.caps;
            continue;
        }
        const float deep = 0.45f * std::min(m.rise, 600.0f);
        float down = 60.0f, wide = 420.0f + 160.0f * u();
        for (std::size_t k = 0; k < 5; ++k) {
            const Part from = cap[k < cap.size() ? k : 0], to{down, (u() - 0.5f) * 0.4f * wide, wide, m.height - deep + 45.0f * static_cast<float>(k), deep + 200.0f - 45.0f * static_cast<float>(k)};
            add(lerpf(from.down, to.down, blown), lerpf(from.side, to.side, blown), lerpf(from.radius, to.radius, blown), lerpf(from.base, to.base, blown), lerpf(from.high, to.high, blown));
            down += 0.85f * wide;
            wide *= 0.86f;
        }
        ++s.banners;
    }
}
struct Along { float x, z, speed; };
Along along_of(const CloudGroundMap& m) {
    const double angle = 2.0 * 3.14159265358979323846 * m.turn / CloudGroundMap::kTurns;
    return {static_cast<float>(dm::sin(angle)), static_cast<float>(dm::cos(angle)), static_cast<float>(m.pace) / CloudGroundMap::kPaces};
}
// a texel's four bytes of the land and four of the standing clouds; `own` the domes that can be near it
void texel_bytes(const CloudGroundMap& m, const std::vector<CloudDome>& own, std::uint32_t x, std::uint32_t z, std::uint8_t (&t)[8]) {
    const CloudGround& g = *m.ground;
    const std::uint32_t w = g.width, d = g.depth;
    const auto step = static_cast<float>(g.texel);
    const Along wind = along_of(m);
    const float gain = kLiftGain * wind.speed / (wind.speed + kLiftWind) / (2.0f * step);
    const auto at = [&](std::uint32_t cx, std::uint32_t cz) { return static_cast<std::size_t>(cz) * w + cx; };
    const std::size_t i = at(x, z);
    const float sx = g.ground[at(std::min(x + 1, w - 1), z)] - g.ground[at(x > 0 ? x - 1 : 0, z)], sz = g.ground[at(x, std::min(z + 1, d - 1))] - g.ground[at(x, z > 0 ? z - 1 : 0)];
    t[0] = static_cast<std::uint8_t>(128.0f + std::clamp((sx * wind.x + sz * wind.z) * gain, -1.0f, 1.0f) * 127.0f + 0.5f);
    t[1] = byte_of((g.valley[i] - m.low) / m.span);
    t[2] = byte_of(g.relief[i] / m.span);
    t[3] = byte_of(g.relief[i] > 1.0f ? (g.ground[i] - g.valley[i]) / g.relief[i] : 0.0f);
    WeatherMapTexel v;
    detail::field_at(own, (static_cast<float>(x) + 0.5f) * step, (static_cast<float>(z) + 0.5f) * step, WeatherMap::kFar, v);
    t[4] = byte_of((WeatherMap::kFar - v.reach) / WeatherMap::kSpan);
    t[5] = byte_of((WeatherMap::kFar - v.offset) / WeatherMap::kSpan);
    t[6] = byte_of(((v.reach < WeatherMap::kFar ? v.level : g.valley[i] + g.relief[i]) - m.low) / m.span);
    t[7] = byte_of(std::sqrt(v.steep / WeatherMap::kSteepest));
}
}  // namespace

CloudGroundMap start_cloud_ground_map(std::shared_ptr<const CloudGround> ground, std::int32_t turn, std::int32_t pace) {
    CloudGroundMap m;
    m.ground = std::move(ground);
    m.turn = turn;
    m.pace = pace;
    if (!m.ground) return m;
    const CloudGround& g = *m.ground;
    m.width = g.width;
    m.depth = g.depth;
    m.low = std::floor(std::min(g.valley_low, g.lowest) / 16.0f) * 16.0f;
    m.span = std::max(std::ceil((std::max(g.highest, g.valley_high + g.most_relief) - m.low) / 255.0f), 1.0f) * 255.0f;
    const Along wind = along_of(m);
    standing_clouds(m, g, wind.speed, {wind.x, wind.z});
    m.standing_low = m.low + m.span;
    m.standing_high = m.low;
    for (const CloudDome& s : m.standing) {
        m.standing_low = std::min(m.standing_low, s.level);
        m.standing_high = std::max(m.standing_high, s.level - s.offset * s.steep * kStandsWide);
    }
    // hills gather nothing
    m.gather = g.most_relief > kReliefFrom ? CloudGroundMap::kGatherMost : 0.0f;
    return m;
}

void fill_cloud_ground_map(CloudGroundMap& m) {
    if (!m.ground) return;
    const std::uint32_t w = m.width, d = m.depth;
    m.rgba.assign(static_cast<std::size_t>(w) * d * 8, 0);
    constexpr std::uint32_t kTile = 8;
    std::vector<float> most((d + kTile - 1) / kTile, 0.0f);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"weather.ground_map", "weather", (d + kTile - 1) / kTile, 1, [&](std::size_t b, std::size_t e) {
        std::vector<CloudDome> own;
        const auto step = static_cast<float>(m.ground->texel);
        for (std::size_t tz = b; tz < e; ++tz)
            for (std::uint32_t tx = 0; tx < (w + kTile - 1) / kTile; ++tx) {
                const std::uint32_t x0 = tx * kTile, z0 = static_cast<std::uint32_t>(tz) * kTile;
                detail::domes_of(m.standing, static_cast<float>(x0) * step, static_cast<float>(z0) * step, kTile * step, own);
                for (std::uint32_t z = z0; z < std::min(z0 + kTile, d); ++z)
                    for (std::uint32_t x = x0; x < std::min(x0 + kTile, w); ++x) {
                        std::uint8_t t[8];
                        texel_bytes(m, own, x, z, t);
                        most[tz] = std::max(most[tz], gathered(static_cast<float>(t[3]) / 255.0f, (static_cast<float>(t[0]) - 128.0f) / 127.0f));
                        std::uint8_t* land = &m.rgba[(static_cast<std::size_t>(z) * 2 * w + x) * 4];
                        std::copy_n(t, 4, land);
                        std::copy_n(t + 4, 4, land + static_cast<std::size_t>(w) * 4);
                    }
            }
    }, &done});
    jobs::wait(done);
    m.gather = std::min(*std::max_element(most.begin(), most.end()), m.gather);
    m.hash = core::xxh64(m.rgba.data(), m.rgba.size(), 0);
}

CloudGroundTexel cloud_ground_at(const CloudGroundMap& m, double x, double z) {
    CloudGroundTexel t;
    if (!m.ground) return t;
    const CloudGround& g = *m.ground;
    const double out = std::max({std::abs(x - g.centre[0]) - g.half[0], std::abs(z - g.centre[1]) - g.half[1], 0.0});
    t.edge = 1.0f - smooth(0.0f, 1.0f, static_cast<float>(out / CloudGround::kMargin));
    const double u = std::clamp((x - g.x) / g.texel - 0.5, 0.0, static_cast<double>(m.width - 1)), v = std::clamp((z - g.z) / g.texel - 0.5, 0.0, static_cast<double>(m.depth - 1));
    const auto x0 = static_cast<std::uint32_t>(u), z0 = static_cast<std::uint32_t>(v), x1 = std::min(x0 + 1, m.width - 1), z1 = std::min(z0 + 1, m.depth - 1);
    const auto fx = static_cast<float>(u - x0), fz = static_cast<float>(v - z0);
    std::uint8_t near[4][8];
    if (m.rgba.empty()) {
        // the domes a tile's texels are built from, so a texel is the same byte for byte
        thread_local std::vector<CloudDome> own;
        const auto step = static_cast<float>(g.texel);
        for (std::uint32_t k = 0; k < 4; ++k) {
            const std::uint32_t cx = k % 2 == 0 ? x0 : x1, cz = k < 2 ? z0 : z1;
            detail::domes_of(m.standing, static_cast<float>(cx / 8 * 8) * step, static_cast<float>(cz / 8 * 8) * step, 8.0f * step, own);
            texel_bytes(m, own, cx, cz, near[k]);
        }
    } else {
        for (std::uint32_t k = 0; k < 4; ++k) {
            const std::uint8_t* land = &m.rgba[(static_cast<std::size_t>(k < 2 ? z0 : z1) * 2 * m.width + (k % 2 == 0 ? x0 : x1)) * 4];
            std::copy_n(land, 4, near[k]);
            std::copy_n(land + static_cast<std::size_t>(m.width) * 4, 4, near[k] + 4);
        }
    }
    float c[8];
    for (std::uint32_t k = 0; k < 8; ++k) {
        const auto at = [&](std::uint32_t corner) { return static_cast<float>(near[corner][k]) / 255.0f; };
        c[k] = lerpf(lerpf(at(0), at(1), fx), lerpf(at(2), at(3), fx), fz);
    }
    t.lift = std::clamp((c[0] * 255.0f - 128.0f) / 127.0f, -1.0f, 1.0f);
    t.valley = m.low + c[1] * m.span;
    t.relief = c[2] * m.span;
    t.height = c[3];
    t.reach = WeatherMap::kFar - c[4] * WeatherMap::kSpan;
    t.offset = WeatherMap::kFar - c[5] * WeatherMap::kSpan;
    t.base = m.low + c[6] * m.span;
    t.steep = c[7] * c[7] * WeatherMap::kSteepest;
    return t;
}

float cloud_most_coverage(const CloudGroundMap* map, const CloudLand& land, float coverage) {
    return map != nullptr ? unit01(coverage + land.strength * 4.0f * coverage * (1.0f - coverage) * map->gather) : coverage;
}

namespace {
constexpr float kAirSteep = 1.9f;         // m an outline can come nearer a metre of the way: 1 and the steepest of the two waves times the longest breath
// m the outline of a cloud that is held so far draws back by
float withheld_by(const CloudLand& land, float held) { return (1.0f - held) * kWithheld + (1.0f - land.air) * (kBreath[0] - kBreath[1] * unit01(land.peaks)); }
}  // namespace

CloudPlace cloud_place(const CloudGroundTexel* ground, const CloudLand& land, float coverage, float base) {
    CloudPlace p{coverage, base, land.spread, CloudPlace::kNone};
    if (ground == nullptr) return p;
    if (land.above_ground) p.base += ground->valley;
    const float hold = land.strength * ground->edge * smooth(kReliefFrom, kReliefFull, ground->relief);
    if (!(hold > 0.0f)) return p;
    const float summit = ground->valley + ground->relief;
    // high over the summits the land lets go
    const float near = 1.0f - smooth(0.0f, kFree, p.base - summit), pull = hold * near * unit01(land.peaks / kPull);
    p.coverage = unit01(coverage + hold * near * 4.0f * coverage * (1.0f - coverage) * gathered(ground->height, ground->lift));
    p.base += (std::min(p.base, summit - ground->relief * land.peaks) - p.base) * pull;
    p.base -= hold * near * kLiftBase * ground->relief * ground->lift;
    p.spread += hold * near * kReliefSpread * ground->relief;
    p.over = pull;
    p.summit = summit;
    if (pull * land.stands > 0.0f) p.withheld = withheld_by(land, pull * land.stands);
    return p;
}

CloudMeet cloud_meet(const WeatherMapTexel& d, const CloudGroundTexel* ground, const CloudPlace& own, const CloudPlace& here) {
    CloudMeet m;
    m.reach = d.reach;
    m.offset = d.offset;
    m.steep = d.steep;
    m.base = own.base + 0.5f * own.spread * d.level;
    m.coverage = own.coverage;
    m.over = here.over;
    m.summit = here.summit;
    if (ground == nullptr || here.withheld >= CloudPlace::kNone) return m;
    const float reach = ground->reach + here.withheld, best = std::min(d.reach, reach);
    const float a = std::max(1.0f - (d.reach - best) / kMeetBlend, 0.0f), b = std::max(1.0f - (reach - best) / kMeetBlend, 0.0f), t = b * b / (a * a + b * b);
    // it comes down with the place's base, its top stays
    const float base = std::min(ground->base, here.base + kCapOver), low = smooth(-0.5f * kMeetBase, 0.5f * kMeetBase, d.reach - reach);
    m.base = lerpf(m.base, base, low);
    if (!(t > 0.0f)) return m;
    m.reach = best;
    m.offset = lerpf(d.offset, ground->offset + here.withheld, t);
    m.steep = lerpf(d.steep, ground->steep, t);
    m.coverage = lerpf(own.coverage, here.coverage, t);
    m.stands = t;
    m.raise = t * (ground->base - base);
    // drawing back it grows narrower round its summit, not lower
    m.least = t * std::max(-ground->offset, 0.0f) * ground->steep;
    return m;
}

CloudCover cloud_cover_at(const ResolvedWeather& r, std::span<const ResolvedZone> zones, double x, double z) {
    const float world_type = unit01(r.cloud_type);
    float type = world_type, altitude = r.cloud_altitude;
    CloudCover c{r.cloud_coverage, r.cloud_density, 0.0f, 1.0f, r.cloud_terrain, r.cloud_peaks};
    for (const ResolvedZone& zone : zones) {
        const auto w = static_cast<float>(zone_footprint_weight(zone, x, z));
        if (!(w > 0)) continue;
        c.coverage = lerpf(c.coverage, zone.weather.cloud_coverage, w);
        c.density = lerpf(c.density, zone.weather.cloud_density, w);
        type = lerpf(type, zone.weather.cloud_type, w);
        altitude = lerpf(altitude, zone.weather.cloud_altitude, w);
        c.terrain = lerpf(c.terrain, zone.weather.cloud_terrain, w);
        c.peaks = lerpf(c.peaks, zone.weather.cloud_peaks, w);
    }
    c.type_shift = type - world_type;
    c.rise = altitude / std::max(r.cloud_altitude, 1.0f);
    return c;
}

namespace {
// clouds.slang's constants of the same names
constexpr float kHeapWiden = 75.0f, kFieldThick = 2335.0f, kFieldNear = 300.0f, kStandsGrown = 3.2f, kStandsMost = 1.4f, kStandsSlim = 2.6f, kStandsWidest = 1650.0f;
constexpr float kAnvilFrom[2] = {900.0f, 1800.0f}, kAnvilMassed[2] = {300.0f, 900.0f};
float type_base(const CloudTypeColumns& types, float type, float rise) { return std::max(cloud_type_column(types, type).base * rise, 100.0f); }
}  // namespace

CloudBody cloud_body(const CloudMeet& m, const CloudTypeColumns& types, float sky_type, float own_type, float rise) {
    CloudBody c;
    c.reach = m.reach;
    c.stands = m.stands;
    c.coverage = m.coverage;
    const float reach = cloud_reach(m.coverage) + kHeapWiden;
    c.type = cloud_type_column(types, unit01(own_type));
    c.closing = unit01((m.coverage - 0.9f) * 10.0f);
    c.gap = m.coverage > 0.0f ? std::max(m.reach - reach, 0.0f) : WeatherMap::kFar;
    c.size = std::max(reach - m.offset, 1.0f);
    // an anvil spreads from a grown cloud, never from a scrap
    const float massed = unit01(2.0f * c.closing);
    c.anvil = c.type.anvil * smooth(lerpf(kAnvilFrom[0], kAnvilMassed[0], massed), lerpf(kAnvilFrom[1], kAnvilMassed[1], massed), c.size) * (1.0f - m.stands);
    c.heap = (1.0f - c.closing) * (1.0f - c.anvil);
    c.rho = c.gap > 0.0f ? 1.0f + c.gap / c.size : unit01(1.0f - (reach - m.reach) / c.size);
    const float grown = c.type.thick / kFieldThick, most = c.type.thick / 1.5f, wide = c.size - kHeapWiden;
    c.tall = std::min(wide * m.steep * grown, most);
    // a cloud at a summit covers it whatever the sky's type is, unless it is too narrow, and grows over it higher than that type's heaps beside it
    if (m.stands > 0.0f) c.tall = lerpf(c.tall, std::max(std::min(std::clamp(wide * m.steep, m.least, m.least * kStandsWide) + m.raise, kStandsSlim * wide), std::min(wide * kStandsGrown * grown, kStandsMost * most)), m.stands);
    c.tall = std::max(c.tall, 1.0f);
    const float top = c.tall + std::min(0.9f * std::min(c.size, c.tall) + 120.0f, 420.0f), sky = type_base(types, unit01(sky_type), rise);
    c.base = lerpf(type_base(types, unit01(own_type), rise), sky, c.heap) + (m.base - sky);
    float deck = lerpf(c.type.thin, c.type.thick, 0.5f + 0.5f * c.anvil);
    deck += std::max(m.summit + kDeckOver - c.base - deck, 0.0f) * m.over;
    c.top = c.base + lerpf(deck, top, c.heap);
    return c;
}

float cloud_air(double x, double z, const double (&air)[2]) {
    // about 25 minutes from dry to moist and back at 4 m/s, half of that in a storm
    x = x * kAirPlace + air[0];
    z = z * kAirPlace + air[1];
    constexpr double kTurn = 2.0 * 3.14159265358979323846;
    const double a = x * kAirWaves[0] + z * kAirWaves[1], b = x * kAirWaves[2] + z * kAirWaves[3];
    return static_cast<float>(0.5 + 0.25 * (dm::sin(kTurn * (a - std::floor(a))) + dm::sin(kTurn * (b - std::floor(b)))));
}

CloudLand cloud_land(const ResolvedWeather& r, const CloudCover& cover, float air, std::uint32_t layer) {
    const bool above = r.cloud_altitude_above == CloudHeight::Ground;
    // the second layer keeps its height, the land shapes its cover
    if (layer != 0) return {cover.terrain, 0.0f, 0.0f, 0.0f, 0.0f, above};
    // stable air's low clouds lie as bands on the slopes, they do not rise over a summit
    return {cover.terrain, cover.peaks, r.cloud_spread, smooth(0.1f, 0.4f, unit01(r.cloud_type) + cover.type_shift), air, above};
}

CloudLayer cloud_layer(const ResolvedWeather& r, std::uint32_t layer) {
    CloudLayer l{layer, weather_map_inputs(r), layer == 0 ? cloud_type_columns(r.cloud_altitude, r.cloud_thickness) : cloud_type_columns(r.second_altitude, r.second_thickness)};
    if (layer != 0) l.map.cloud_type = r.second_type;
    return l;
}

CloudBody cloud_body_at(const CloudSky& sky, const CloudLayer& l, double x, double z, double plan_x, double plan_z) {
    const ResolvedWeather& r = sky.weather;
    CloudCover here = cloud_cover_at(r, sky.zones, x, z);
    if (l.layer != 0) {
        here.coverage = r.second_coverage;
        here.density = r.second_density;
        here.type_shift = 0;
        here.rise = 1;
    }
    if (!(here.coverage > 0.0f)) here.coverage = 0.0f;
    const float type = unit01(l.map.cloud_type) + here.type_shift, base = type_base(l.types, unit01(type), here.rise);
    const CloudLand land = cloud_land(r, here, cloud_air(x, z, sky.air), l.layer);
    const float widest = cloud_reach(cloud_most_coverage(sky.ground, land, here.coverage)) + kHeapWiden, limit = std::min(widest + kFieldNear, WeatherMap::kFar);
    const WeatherMapTexel m = weather_map_texel(l.map, plan_x + (l.layer != 0 ? kSecondAside[0] : 0.0), plan_z + (l.layer != 0 ? kSecondAside[1] : 0.0), limit);
    CloudGroundTexel under, at;
    if (sky.ground != nullptr) {
        // the cloud's centre in the world, the same at every height of one that leans
        under = cloud_ground_at(*sky.ground, plan_x - sky.drift[0] + static_cast<double>(m.centre_x), plan_z - sky.drift[1] + static_cast<double>(m.centre_z));
        at = cloud_ground_at(*sky.ground, x, z);
    }
    const CloudGroundTexel* ground = sky.ground != nullptr ? &at : nullptr;
    const CloudPlace own = cloud_place(ground != nullptr ? &under : nullptr, land, here.coverage, base), place = cloud_place(ground, land, here.coverage, base);
    CloudBody c = cloud_body(cloud_meet(m, ground, own, place), l.types, type, m.type + here.type_shift, here.rise);
    c.density = here.density;
    // a standing cloud's outline comes nearer than the way to it says where the air is moister there
    const float held = land.strength * unit01(land.peaks / kPull) * land.stands;
    const float standing = ground != nullptr && held > 0.0f ? (at.reach + withheld_by(land, held) - widest) / kAirSteep : WeatherMap::kFar;
    c.free = here.coverage > 0.0f ? std::max(std::min(m.reach - widest, standing), 0.0f) : WeatherMap::kFar;
    return c;
}

CloudOver cloud_over(const CloudSky& sky, double x, double z, std::uint32_t layer) {
    const CloudBody c = cloud_body_at(sky, cloud_layer(sky.weather, layer), x, z, x + sky.drift[0], z + sky.drift[1]);
    CloudOver out;
    out.cloud = c.coverage > 0.0f && (c.gap <= 0.0f || c.closing >= 1.0f);
    out.base = c.base;
    out.top = c.top;
    // a heap is as high over a point as its dome is there
    if (c.closing <= 0.0f && c.anvil <= 0.0f) out.top = c.base + c.tall * static_cast<float>(dm::pow(std::max(1.0 - dm::pow(static_cast<double>(std::min(c.rho, 1.0f)), 2.5), 0.0), 0.4));
    out.coverage = c.coverage;
    out.gap = c.gap;
    out.stands = c.stands;
    return out;
}

float cloud_plane(const CloudSky& sky, std::uint32_t layer) {
    const float set = layer == 0 ? sky.weather.cloud_altitude : sky.weather.second_altitude;
    if (sky.weather.cloud_altitude_above != CloudHeight::Ground || sky.ground == nullptr || !sky.ground->ground) return set;
    const CloudGround& g = *sky.ground->ground;
    return set + cloud_ground_at(*sky.ground, g.centre[0], g.centre[1]).valley;
}

float cloud_base_at(const CloudSky& sky, double x, double z) {
    const CloudOver first = cloud_over(sky, x, z, 0);
    if (!(sky.weather.second_coverage > 0.0f)) return first.base;
    const CloudOver second = cloud_over(sky, x, z, 1);
    if (first.cloud && second.cloud) return std::min(first.base, second.base);
    return first.cloud || (!second.cloud && first.coverage > 0.0f) ? first.base : second.base;
}

CloudShell cloud_shell(const CloudSky& sky, std::uint32_t layer, float type_low, float type_high) {
    const ResolvedWeather& r = sky.weather;
    const CloudTypeColumns types = cloud_layer(r, layer).types;
    CloudCover first{layer == 0 ? r.cloud_coverage : r.second_coverage, 0, 0, 1, r.cloud_terrain, r.cloud_peaks};
    float rise_low = 1, rise_high = 1, cover = first.coverage;
    if (layer == 0) for (const ResolvedZone& z : sky.zones) {
        const float rise = z.weather.cloud_altitude / std::max(r.cloud_altitude, 1.0f);
        rise_low = std::min(rise_low, rise);
        rise_high = std::max(rise_high, rise);
        cover = std::max(cover, z.weather.cloud_coverage);
        first.terrain = std::max(first.terrain, z.weather.cloud_terrain);
        first.peaks = std::max(first.peaks, z.weather.cloud_peaks);
    }
    CloudShell s{1e9f, 0.0f};
    float base_high = 0, thickest = 0;
    type_low = unit01(type_low);
    type_high = unit01(type_high);
    for (const float type : {type_low, type_high, 1.0f / 3.0f, 2.0f / 3.0f}) {
        if (type < type_low || type > type_high) continue;
        const CloudTypeColumn c = cloud_type_column(types, type);
        s.low = std::min(s.low, std::max(c.base * rise_low, 100.0f));
        const float base = std::max(c.base * rise_high, 100.0f);
        s.high = std::max(s.high, base + std::max(c.thick, c.thick / 1.5f + 420.0f));
        base_high = std::max(base_high, base);
        thickest = std::max(thickest, c.thick);
    }
    CloudLand land = cloud_land(r, first, 1.0f, layer);
    float spread = land.spread;
    if (sky.ground != nullptr && sky.ground->ground) {
        const CloudGround& g = *sky.ground->ground;
        const float set = s.low, all = g.valley_high + g.most_relief;
        if (land.above_ground) {
            s.low += g.valley_low;
            s.high += g.valley_high;
            base_high += g.valley_high;
        }
        const float near = 1.0f - smooth(0.0f, kFree, s.low - all);
        if (land.strength * near > 0.0f && g.most_relief > kReliefFrom) {
            const float step = g.most_relief / static_cast<float>(CloudGround::kReliefs), pulls = unit01(land.peaks / kPull);
            float low = s.low;
            for (std::uint32_t k = 0; k < CloudGround::kReliefs; ++k) {
                const float valley = g.valley_of[k][0], least = static_cast<float>(k) * step, most = least + step, hold = land.strength * smooth(kReliefFrom, kReliefFull, most);
                if (valley > 1e8f || !(hold > 0.0f)) continue;
                const float base = land.above_ground ? set + valley : set, by = hold * (1.0f - smooth(0.0f, kFree, base - g.valley_of[k][1] - most));
                low = std::min(low, base + (std::min(base, valley + least * (1.0f - land.peaks)) - base) * by * pulls - by * (kLiftBase + 0.5f * kReliefSpread) * most);
            }
            s.low = low;
            s.high += land.strength * near * (kLiftBase + 0.5f * kReliefSpread) * g.most_relief;
            if (land.strength * pulls > 0.0f && cloud_most_coverage(sky.ground, land, cover) > 0.9f) s.high = std::max(s.high, all + kDeckOver);
            if (land.strength * pulls * land.stands > 0.0f && !sky.ground->standing.empty()) {
                // the clouds at summits: from the lowest of their bases to the top the widest can have
                const float wide = kStandsWidest * thickest / kFieldThick, most = thickest / 1.5f;
                s.low = std::min(s.low, sky.ground->standing_low);
                s.high = std::max({s.high, sky.ground->standing_high + 420.0f, base_high + kCapOver + std::min(wide * kStandsGrown, kStandsMost * most) + 420.0f});
            }
        }
    }
    s.low -= 0.5f * spread;
    s.high += 0.5f * spread;
    return s;
}

CloudShell cloud_open_shell(const CloudSky& sky, std::uint32_t layer, float type_low, float type_high) {
    CloudSky open = sky;
    open.zones = {};
    open.ground = nullptr;
    const float up = cloud_plane(sky, layer) - cloud_plane(open, layer);
    const CloudShell s = cloud_shell(open, layer, type_low, type_high);
    return {s.low + up, s.high + up};
}

void raise_clouds(ResolvedWeather& weather, std::span<ResolvedZone> zones, float day_share) {
    const float up = weather.cloud_day_rise * day_share;
    if (!(up > 0.0f)) return;
    weather.cloud_altitude += up;
    for (ResolvedZone& z : zones) z.weather.cloud_altitude += up;
}

namespace {
struct Lands {
    struct Land {
        std::shared_ptr<const CloudGround> ground;
        std::shared_ptr<const CloudGroundMap> map;
    };
    std::mutex mutex;
    std::unordered_map<const ecs::World*, Land> map;
};
// never destroyed: a World that outlives the statics of this file still calls release from its destructor
Lands& lands() {
    static Lands* l = new Lands;
    return *l;
}
void release(ecs::World& world) {
    Lands& l = lands();
    const std::lock_guard<std::mutex> lock(l.mutex);
    l.map.erase(&world);
}
const schema::Registration g_world_hook{[] { ecs::on_world_destroy(&release); }};
}  // namespace

void set_cloud_ground(ecs::World& world, std::shared_ptr<const CloudGround> ground) {
    Lands& l = lands();
    const std::lock_guard<std::mutex> lock(l.mutex);
    if (ground) l.map[&world] = {std::move(ground), nullptr};
    else l.map.erase(&world);
}
std::shared_ptr<const CloudGround> cloud_ground(const ecs::World& world) {
    Lands& l = lands();
    const std::lock_guard<std::mutex> lock(l.mutex);
    const auto it = l.map.find(&world);
    return it != l.map.end() ? it->second.ground : nullptr;
}
std::shared_ptr<const CloudGroundMap> cloud_ground_map(const ecs::World& world, float wind_speed, float wind_direction) {
    const std::array<std::int32_t, 2> wind = cloud_ground_wind(wind_speed, wind_direction);
    Lands& l = lands();
    const std::lock_guard<std::mutex> lock(l.mutex);
    const auto it = l.map.find(&world);
    if (it == l.map.end()) return nullptr;
    Lands::Land& land = it->second;
    if (!land.map || land.map->turn != wind[0] || land.map->pace != wind[1]) land.map = std::make_shared<const CloudGroundMap>(start_cloud_ground_map(land.ground, wind[0], wind[1]));
    return land.map;
}

CloudMoment cloud_moment(ecs::World& world, std::uint64_t step, std::uint32_t base_hz) {
    CloudMoment m;
    const Weather* w = find_weather(world);
    m.weather = w != nullptr ? resolve(*w, step, base_hz) : ResolvedWeather{};
    m.zones = zones_at(world, step, base_hz, false);
    if (const Sky* sky = find_sky(world); sky != nullptr) raise_clouds(m.weather, m.zones, cloud_day_share(hours_at(*sky, step, base_hz)));
    m.ground = cloud_ground_map(world, m.weather.wind_speed, m.weather.wind_direction);
    if (w != nullptr) {
        const WindWay way = wind_way(world, static_cast<double>(step) / std::max<std::uint32_t>(1, base_hz), base_hz);
        for (std::size_t k = 0; k < 2; ++k) {
            m.drift[k] = -way.wind[k];
            m.air[k] = -way.air[k];
        }
    }
    return m;
}

CloudLandReport cloud_land_report(const CloudSky& sky) {
    CloudLandReport out;
    if (sky.ground == nullptr || sky.ground->ground == nullptr) return out;
    const CloudGround& g = *sky.ground->ground;
    out.land = true;
    out.highest = g.highest;
    out.x = g.highest_at[0];
    out.z = g.highest_at[1];
    out.base_low = 1e9f;
    out.base_high = -1e9f;
    const CloudTypeColumns types = cloud_type_columns(sky.weather.cloud_altitude, sky.weather.cloud_thickness);
    const auto look = [&](double x, double z, float height) {
        const CloudCover here = cloud_cover_at(sky.weather, sky.zones, x, z);
        const CloudGroundTexel at = cloud_ground_at(*sky.ground, x, z);
        const CloudPlace place = cloud_place(&at, cloud_land(sky.weather, here, 1.0f, 0), here.coverage, type_base(types, unit01(unit01(sky.weather.cloud_type) + here.type_shift), here.rise));
        const float low = place.base - 0.5f * place.spread;
        out.base_low = std::min(out.base_low, low);
        out.base_high = std::max(out.base_high, place.base + 0.5f * place.spread);
        ++out.summits;
        if (here.coverage > 0.0f && height >= low) ++out.reached;
    };
    for (const CloudGround::Summit& s : g.summits) look(s.x, s.z, s.height);
    if (g.summits.empty()) look(out.x, out.z, out.highest);
    return out;
}

std::string cloud_land_line(const CloudLandReport& r) {
    if (!r.land) return "The world has no terrain: the clouds keep their set height.";
    char text[256];
    const auto metres = [](float v) { return static_cast<double>(v); };
    if (!r.reaches()) std::snprintf(text, sizeof text, "No ground reaches the clouds: the highest is %.0f m, the lowest cloud over it %.0f m.", metres(r.highest), metres(r.base_low));
    else std::snprintf(text, sizeof text, "Highest ground %.0f m, clouds from %.0f to %.0f m over the summits: %u of %u reach them.", metres(r.highest), metres(r.base_low), metres(r.base_high), r.reached, r.summits);
    return text;
}

}  // namespace jage::weather
