// The wake field (manual 37, "Wakes"): the Kelvin pattern's arm angle and transverse wavelength in the rendered fine level, a vessel at
// rest, the defaults without tracks, determinism, and no hard edge at a ribbon's border.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "phase.hpp"
#include "wake_render.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
constexpr double kPi = 3.14159265358979323846;

// a still lake 1200 m square with its surface at y = 0 and a camera 60 m over its centre looking down
e::Entity lake_world(e::World& w) {
    wa::link_water_components();
    rn::link_renderer_components();
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {1200, 2, 1200};
    const e::Entity cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 60, 0};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    // a sun 40 degrees up: the foam is lit and the slopes move its glint
    const e::Entity sun = w.create<Transform, rn::Light>();
    w.get<Transform>(sun)->rotation = {-0.34202014f, 0, 0, 0.93969262f};
    w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*w.get<rn::Light>(sun), 3);
    return lake;
}
rn::RenderSettings settings(rn::WaterWeatherTier tier = rn::WaterWeatherTier::High) {
    rn::RenderSettings s;
    s.width = 160;
    s.height = 90;
    s.time_seconds = 100;
    s.water_weather_tier = tier;
    return s;
}

struct Level {
    wa::WakeLevelRead read;
    [[nodiscard]] double texel() const { return static_cast<double>(read.extent) / read.texels; }
    [[nodiscard]] double x_of(std::uint32_t c) const { return read.centre_x - 0.5 * static_cast<double>(read.extent) + (c + 0.5) * texel(); }
    [[nodiscard]] double z_of(std::uint32_t r) const { return read.centre_z + 0.5 * static_cast<double>(read.extent) - (r + 0.5) * texel(); }
    [[nodiscard]] float at(std::uint32_t c, std::uint32_t r, std::uint32_t ch) const { return read.rgba[(std::size_t{r} * read.texels + c) * 4 + ch]; }
    [[nodiscard]] float slope(std::uint32_t c, std::uint32_t r) const { return std::hypot(at(c, r, 0), at(c, r, 1)); }
};

// The three vessels of the stills: a blunt cargo vessel on a gentle curve, a long one straight, a launch on a tighter curve
std::vector<wa::WakeTrack> three_tracks(double time) {
    return {wa::steady_wake(-120, -60, 80, 3.6f, 0.15f, 60, time, 110, 11.4f, 0.85f, 0.6f), wa::steady_wake(60, 140, 100, 5.8f, 0, 60, time, 135, 14, 0.5f, 0.5f),
            wa::steady_wake(40, -20, 60, 5.7f, 1.2f, 60, time, 12, 3.5f, 0.3f, 0.8f)};
}
}  // namespace

JAGE_TEST(wake, the_picture_clips_the_track_at_the_hull_even_across_a_sample) {
    wa::WakeTrack track;
    track.time = 10;
    track.samples = {{0, 0, 3, 10, 0}, {-0.1, 0, 1, 10, 0.01f}, {-0.4, 0, 359, 8, 0.04f, 0.5f}};
    e::World world;
    wa::submit_wake(world, track);
    auto clipped = wa::picture_wakes(world, 0.025);
    JAGE_CHECK(clipped.size() == 1);
    if (clipped.size() != 1) return;
    track = std::move(clipped.front());
    JAGE_CHECK(track.samples.size() == 2 && std::fabs(track.time - 9.975) < 1e-9);
    if (track.samples.size() != 2) return;
    const auto& head = track.samples.front();
    JAGE_CHECK(std::fabs(head.x + 0.25) < 1e-6 && head.age == 0 && std::fabs(head.heading) < 1e-5f);
    JAGE_CHECK(std::fabs(head.speed - 9) < 1e-5f && std::fabs(head.propeller - 0.75f) < 1e-5f);
    JAGE_CHECK(std::fabs(track.samples.back().age - 0.015f) < 1e-6f);
}

JAGE_TEST(wake, the_contact_band_and_wash_follow_the_hull_between_steps) {
    const auto dev = jage::test::create_native_device("water-wake-clock");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    auto s = settings(rn::WaterWeatherTier::Low);
    s.sim_base_hz = 30;
    s.sim_step = 3000;
    wa::WakeTrack track;
    track.time = 100;
    track.samples = {{0, 0, 90, 10, 0}, {-0.5, 0, 90, 10, 0.05f}, {-20, 0, 90, 10, 2}};
    wa::submit_wake(w, track);
    std::vector<std::uint8_t> px;
    wa::WakeLevelRead whole, between, reference;
    JAGE_CHECK(r.render_to_image(w, s, px, error) && r.render_to_image(w, s, px, error) && wa::read_wake(r, 0, whole));
    s.sim_alpha = 0.25;
    JAGE_CHECK(r.render_to_image(w, s, px, error) && wa::read_wake(r, 0, between));
    JAGE_CHECK(!between.rgba.empty() && whole.rgba != between.rgba);
    const auto kept = wa::wakes(w);
    JAGE_CHECK(kept.size() == 1 && !kept.front().samples.empty() && kept.front().samples.front().x == 0);
    wa::clear_wakes(w);
    track.time -= 0.025;
    track.samples.front().x = -0.25;
    track.samples[1].age = 0.025f;
    track.samples[2].age -= 0.025f;
    wa::submit_wake(w, track);
    s.sim_alpha = 1;
    JAGE_CHECK(r.render_to_image(w, s, px, error) && wa::read_wake(r, 0, reference) && between.rgba == reference.rgba);
    wa::detach_renderer(r);
}

// Acceptance: a source moving straight at 4 m/s for 60 s draws Kelvin arms at 19.5 degrees within 1 and transverse waves of
// 2 pi U^2 / g within 5 percent on its centre line; at rest it draws no slope and no foam, only its contact band's turbulence.
JAGE_TEST(wake, kelvin_arms_and_transverse_wavelength_at_4_m_s) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-kelvin");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    const double bow_x = 156, U = 4;
    // the vessel's centre at x = 150 heading along +x (90 degrees), 12 m long
    wa::submit_wake(w, wa::steady_wake(150, 0, 90, static_cast<float>(U), 0, 60, 100, 12, 3.5f, 0.5f, 0.5f));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    Level f;
    JAGE_CHECK(wa::read_wake(r, 0, f.read) && !f.read.rgba.empty());
    if (f.read.rgba.empty()) { wa::detach_renderer(r); return; }
    const std::uint32_t n = f.read.texels;
    // the centre line from 60 to 200 m behind the bow, on the row next to z = 0: the transverse waves' wavelength is the lag that best
    // repeats the slope along the track (its autocorrelation's first peak past 5 m; the peaked crests' harmonic adds zeros, not period)
    std::uint32_t row = 0;
    for (std::uint32_t rr = 0; rr < n; ++rr) if (std::fabs(f.z_of(rr) - 0.125) < 1e-6) row = rr;
    std::vector<double> line;
    for (std::uint32_t c = 0; c < n; ++c) {
        const double sc = bow_x - f.x_of(c);
        if (sc >= 60 && sc <= 200) line.push_back(static_cast<double>(f.at(c, row, 0)));
    }
    const double step = static_cast<double>(f.read.extent) / static_cast<double>(n);
    const auto correlation = [&](std::size_t lag) {
        double sum = 0;
        for (std::size_t k = 0; k + lag < line.size(); ++k) sum += line[k] * line[k + lag];
        return sum / static_cast<double>(line.size() - lag);
    };
    std::size_t best = 0;
    double top = -1e300;
    for (std::size_t lag = static_cast<std::size_t>(5.0 / step); lag < static_cast<std::size_t>(20.0 / step) && lag + 2 < line.size(); ++lag)
        if (const double c = correlation(lag); c > top) { top = c; best = lag; }
    const double cm = correlation(best - 1), cp = correlation(best + 1);
    const double shift = (cm - cp) / (2.0 * (cm - 2.0 * top + cp));
    const double expected = 2 * kPi * U * U / 9.81;
    const double wavelength = (static_cast<double>(best) + shift) * step;
    std::printf("transverse wavelength on the centre line %.3f m (the slope's autocorrelation over %zu texels), expected %.3f m (%.2f %%)\n", wavelength, line.size(), expected, 100.0 * (wavelength / expected - 1.0));
    JAGE_CHECK(std::fabs(wavelength / expected - 1.0) < 0.05);
    // the arm at each distance behind the bow: where the slope's energy (summed over three wavelengths along) falls to half its peak
    // on the wedge's outer side, both sides; the arm angle is the slope of those offsets over the distance
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    int points = 0;
    for (double s = 40; s <= 180; s += 10) {
        for (const int side : {1, -1}) {
            std::vector<std::pair<double, double>> profile;
            for (std::uint32_t rr = 0; rr < n; ++rr) {
                const double y = side * f.z_of(rr);
                if (y < 0.2 * s || y > 0.5 * s) continue;
                double env = 0;
                for (std::uint32_t c = 0; c < n; ++c) {
                    const double sc = bow_x - f.x_of(c);
                    if (std::fabs(sc - s) <= 1.5 * expected) env += static_cast<double>(f.slope(c, rr)) * static_cast<double>(f.slope(c, rr));
                }
                profile.emplace_back(y, env);
            }
            std::sort(profile.begin(), profile.end());
            std::size_t peak = 0;
            for (std::size_t k = 0; k < profile.size(); ++k) if (profile[k].second > profile[peak].second) peak = k;
            if (profile.empty() || profile[peak].second <= 0) continue;
            double edge = -1;
            for (std::size_t k = peak; k + 1 < profile.size() && edge < 0; ++k)
                if (profile[k + 1].second < 0.5 * profile[peak].second) {
                    const double a = profile[k].second, b = profile[k + 1].second, h = 0.5 * profile[peak].second;
                    edge = profile[k].first + (profile[k + 1].first - profile[k].first) * (a - h) / (a - b);
                }
            if (edge < 0) continue;
            sx += s; sy += edge; sxx += s * s; sxy += s * edge;
            ++points;
        }
    }
    const double slope = points > 2 ? (points * sxy - sx * sy) / (points * sxx - sx * sx) : 0.0;
    const double angle = std::atan(slope) * 180.0 / kPi;
    std::printf("arm angle %.3f degrees from %d arm edges (19.47 expected)\n", angle, points);
    JAGE_CHECK(std::fabs(angle - 19.47) < 1.0);

    // moored: the same vessel 60 s without moving, propeller stopped, draws no slope and no foam, its contact band's turbulence alone
    wa::clear_wakes(w);
    wa::submit_wake(w, wa::steady_wake(150, 0, 90, 0, 0, 60, 100, 12, 3.5f, 0.5f, 0.5f, 0.0f));
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    for (std::uint32_t level = 0; level < 2; ++level) {
        Level rest;
        JAGE_CHECK(wa::read_wake(r, level, rest.read));
        double slope_max = 0, foam_max = 0, turbulence_max = 0;
        for (std::size_t i = 0; i < rest.read.rgba.size(); i += 4) {
            slope_max = std::max({slope_max, std::fabs(static_cast<double>(rest.read.rgba[i])), std::fabs(static_cast<double>(rest.read.rgba[i + 1]))});
            foam_max = std::max(foam_max, std::fabs(static_cast<double>(rest.read.rgba[i + 2])));
            turbulence_max = std::max(turbulence_max, static_cast<double>(rest.read.rgba[i + 3]));
        }
        std::printf("at rest, level %u: slope %.3g, foam %.3g, contact turbulence %.3f\n", level, slope_max, foam_max, turbulence_max);
        JAGE_CHECK(slope_max == 0 && foam_max == 0 && (level == 1 || turbulence_max > 0.3));
    }
    wa::detach_renderer(r);
}

// Acceptance (R8): without a track no wake texture or pass exists and the frame is the frame of before; after the last track is
// cleared the frame is that frame's bits again.
JAGE_TEST(wake, no_track_no_field_and_the_frame_of_before) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-defaults");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    std::vector<std::uint8_t> a, b, c, d;
    JAGE_CHECK(r.render_to_image(w, settings(), a, error) && r.render_to_image(w, settings(), a, error));
    const wa::RenderStats none = wa::render_stats(r);
    JAGE_CHECK(none.pipelines && !none.wake_textures && none.wake_passes == 0 && none.wake_tracks == 0 && r.water_frame().wake[0] == 0);
    for (const wa::WakeTrack& t : three_tracks(100)) wa::submit_wake(w, t);
    JAGE_CHECK(r.render_to_image(w, settings(), b, error));
    const wa::RenderStats some = wa::render_stats(r);
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) bytes += a[i] != b[i] ? 1u : 0u;
    std::printf("with three tracks: %u drawn, %u texels, %u wake passes, %zu bytes of the frame differ\n", some.wake_tracks, some.wake_texels, some.wake_passes, bytes);
    JAGE_CHECK(some.wake_textures && some.wake_tracks == 3 && some.wake_texels == 2048 && some.wake_passes == 2 && b != a);
    wa::clear_wakes(w);
    JAGE_CHECK(r.render_to_image(w, settings(), c, error));
    JAGE_CHECK(c == a && wa::render_stats(r).wake_passes == 2 && wa::render_stats(r).wake_tracks == 0);
    // the tiers' levels
    for (const auto& [tier, texels] : {std::pair{rn::WaterWeatherTier::Medium, 1024u}, std::pair{rn::WaterWeatherTier::Low, 512u}}) {
        for (const wa::WakeTrack& t : three_tracks(100)) wa::submit_wake(w, t);
        JAGE_CHECK(r.render_to_image(w, settings(tier), d, error));
        wa::WakeLevelRead fine;
        JAGE_CHECK(wa::render_stats(r).wake_texels == texels && wa::read_wake(r, 0, fine) && fine.texels == texels);
        wa::clear_wakes(w);
    }
    wa::detach_renderer(r);
}

// Acceptance (R9): two renders of a frame with three tracks are the same bits, the field and the picture.
JAGE_TEST(wake, three_tracks_render_the_same_bits_twice) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-determinism");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    for (const wa::WakeTrack& t : three_tracks(100)) wa::submit_wake(w, t);
    std::vector<std::uint8_t> a, b;
    wa::WakeLevelRead fa, fb, ca, cb, mip;
    // the first frame makes the lake's runtime material
    JAGE_CHECK(r.render_to_image(w, settings(), a, error));
    JAGE_CHECK(r.render_to_image(w, settings(), a, error) && wa::read_wake(r, 0, fa) && wa::read_wake(r, 1, ca));
    JAGE_CHECK(r.render_to_image(w, settings(), b, error) && wa::read_wake(r, 0, fb) && wa::read_wake(r, 1, cb));
    JAGE_CHECK(a == b && fa.rgba == fb.rgba && ca.rgba == cb.rgba);
    double any = 0;
    std::size_t differ = 0, nan = 0;
    for (std::size_t i = 0; i < fa.rgba.size() && i < fb.rgba.size(); ++i) { differ += fa.rgba[i] != fb.rgba[i] ? 1u : 0u; nan += std::isnan(fa.rgba[i]) ? 1u : 0u; }
    // every value of both levels is defined: inside the wedge and ahead of a bow the shader squares negative numbers
    std::size_t undefined = 0;
    for (const wa::WakeLevelRead* l : {&fa, &ca}) for (const float v : l->rgba) undefined += std::isfinite(v) ? 0u : 1u;
    std::printf("fine values that differ %zu, not a number %zu; values of both levels not finite %zu of %zu\n", differ, nan, undefined, fa.rgba.size() + ca.rgba.size());
    JAGE_CHECK(undefined == 0 && !fa.rgba.empty() && !ca.rgba.empty());
    for (const float v : fa.rgba) any = std::max(any, std::fabs(static_cast<double>(v)));
    std::printf("two renders: frames equal %d, fine levels equal %d, coarse equal %d, largest fine value %.3f\n", a == b, fa.rgba == fb.rgba, ca.rgba == cb.rgba, any);
    JAGE_CHECK(any > 0.05);
    // the mips are made: the fine level's mip 3 holds the box average of mip 0's 8 x 8 texels
    JAGE_CHECK(wa::read_wake(r, 0, mip, 3) && mip.texels == 256);
    double worst = 0, biggest = 0;
    for (std::uint32_t y = 0; y < mip.texels && !mip.rgba.empty(); ++y)
        for (std::uint32_t x = 0; x < mip.texels; ++x) {
            double sum = 0;
            for (std::uint32_t j = 0; j < 8; ++j) for (std::uint32_t i = 0; i < 8; ++i) sum += static_cast<double>(fa.rgba[((std::size_t{y} * 8 + j) * fa.texels + x * 8 + i) * 4 + 2]);
            const double got = static_cast<double>(mip.rgba[(std::size_t{y} * mip.texels + x) * 4 + 2]);
            worst = std::max(worst, std::fabs(got - sum / 64));
            biggest = std::max(biggest, got);
        }
    std::printf("fine mip 3 foam against the box average of mip 0: largest difference %.4f, largest value %.3f\n", worst, biggest);
    JAGE_CHECK(worst < 0.01 && biggest > 0.05);
    wa::detach_renderer(r);
}

// Acceptance: no hard edge: within 2 texels of a ribbon's outer edge every value of the field is under 1e-3, fine and coarse.
JAGE_TEST(wake, every_term_fades_before_the_ribbons_edge) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-border");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    // a launch on a curve and a blunt hull straight, one at a time so no other ribbon lies over the edge
    const wa::WakeTrack tracks[2] = {wa::steady_wake(60, 40, 120, 5.7f, 0.8f, 40, 100, 12, 3.5f, 0.3f, 0.9f), wa::steady_wake(120, -30, 90, 3.6f, 0, 50, 100, 110, 11.4f, 0.85f, 0.6f)};
    for (const wa::WakeTrack& t : tracks) {
        wa::clear_wakes(w);
        wa::submit_wake(w, t);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(w, settings(), px, error));
        const wa::WakeShape shape = wa::wake_shape(wa::OceanTier::High);
        for (std::uint32_t level = 0; level < 2; ++level) {
            Level lv;
            JAGE_CHECK(wa::read_wake(r, level, lv.read));
            if (lv.read.rgba.empty()) continue;
            Level fine;
            JAGE_CHECK(wa::read_wake(r, 0, fine.read));
            const double anchor[2] = {fine.read.centre_x, fine.read.centre_z};
            const wa::detail::WakeRibbon rb = wa::detail::wake_ribbon(t, anchor, shape.coarse.extent / static_cast<float>(shape.coarse.texels));
            const std::size_t rows = rb.vertices.size() / 3;
            // the outline: both sides, the cap's front and the track's end
            std::vector<std::array<double, 4>> edges;
            const auto pos = [&](std::size_t i) { return std::array<double, 2>{anchor[0] + static_cast<double>(rb.vertices[i].x), anchor[1] + static_cast<double>(rb.vertices[i].z)}; };
            for (std::size_t i = 0; i + 1 < rows; ++i)
                for (const std::size_t sidev : {std::size_t{0}, std::size_t{2}}) edges.push_back({pos(i * 3 + sidev)[0], pos(i * 3 + sidev)[1], pos(i * 3 + 3 + sidev)[0], pos(i * 3 + 3 + sidev)[1]});
            edges.push_back({pos(0)[0], pos(0)[1], pos(2)[0], pos(2)[1]});
            edges.push_back({pos(rows * 3 - 3)[0], pos(rows * 3 - 3)[1], pos(rows * 3 - 1)[0], pos(rows * 3 - 1)[1]});
            const double texel = lv.texel(), reach = 2.0 * texel;
            const std::uint32_t n = lv.read.texels;
            std::size_t near = 0, over = 0, inside = 0;
            double worst = 0;
            std::vector<std::uint8_t> seen(std::size_t{n} * n, 0);
            for (const auto& eg : edges) {
                const double x0 = std::min(eg[0], eg[2]) - reach, x1 = std::max(eg[0], eg[2]) + reach, z0 = std::min(eg[1], eg[3]) - reach, z1 = std::max(eg[1], eg[3]) + reach;
                const double left = lv.read.centre_x - 0.5 * static_cast<double>(lv.read.extent), top = lv.read.centre_z + 0.5 * static_cast<double>(lv.read.extent);
                const auto c0 = static_cast<std::int64_t>(std::floor((x0 - left) / texel)), c1 = static_cast<std::int64_t>(std::ceil((x1 - left) / texel));
                const auto r0 = static_cast<std::int64_t>(std::floor((top - z1) / texel)), r1 = static_cast<std::int64_t>(std::ceil((top - z0) / texel));
                for (std::int64_t rr = std::max<std::int64_t>(r0, 0); rr <= std::min<std::int64_t>(r1, n - 1); ++rr)
                    for (std::int64_t cc = std::max<std::int64_t>(c0, 0); cc <= std::min<std::int64_t>(c1, n - 1); ++cc) {
                        const auto c = static_cast<std::uint32_t>(cc), ro = static_cast<std::uint32_t>(rr);
                        const double px_ = lv.x_of(c), pz = lv.z_of(ro);
                        const double ex = eg[2] - eg[0], ez = eg[3] - eg[1], l2 = ex * ex + ez * ez;
                        const double u = l2 > 0 ? std::clamp(((px_ - eg[0]) * ex + (pz - eg[1]) * ez) / l2, 0.0, 1.0) : 0.0;
                        if (std::hypot(px_ - (eg[0] + u * ex), pz - (eg[1] + u * ez)) > reach || seen[std::size_t{ro} * n + c] != 0) continue;
                        seen[std::size_t{ro} * n + c] = 1;
                        ++near;
                        double v = 0;
                        for (std::uint32_t ch = 0; ch < 4; ++ch) v = std::max(v, std::fabs(static_cast<double>(lv.at(c, ro, ch))));
                        worst = std::max(worst, v);
                        over += v >= 1e-3 ? 1u : 0u;
                    }
            }
            for (const float v : lv.read.rgba) inside += std::fabs(static_cast<double>(v)) > 1e-2 ? 1u : 0u;
            std::printf("level %u: %zu texels within 2 texels of the ribbon's edge, %zu at 1e-3 or more, the largest %.3g; %zu values over 1e-2 in the level\n", level, near, over, worst, inside);
            JAGE_CHECK(near > 100 && over == 0 && inside > 100);
        }
    }
    wa::detach_renderer(r);
}

// The CPU's share: the ribbons of twelve 60 s tracks are built and uploaded in under 0.1 ms of a rendered frame (zone water.render.wake).
JAGE_TEST(wake_cost, twelve_tracks_build_in_a_tenth_of_a_millisecond) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-build");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    // the camera 900 m up so all twelve ribbons are in view
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>(), e::type_id<Transform>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks())
            for (std::uint32_t r0 = 0; r0 < v.count; ++r0) { v.get<Transform>()[r0].position.y = 900; v.get<rn::Camera>()[r0].far_plane = 5000; }
    }
    for (int i = 0; i < 12; ++i)
        wa::submit_wake(w, wa::steady_wake(-300.0 + 50.0 * i, -100.0 + 17.0 * i, 80.0f + 3.0f * static_cast<float>(i), 3.0f + 0.3f * static_cast<float>(i), 0.1f * static_cast<float>(i % 4), 60, 100, 12.0f + 10.0f * static_cast<float>(i), 3.5f + static_cast<float>(i), 0.5f, 0.5f));
    std::vector<std::uint8_t> px;
    const auto measure = [&]() {
        std::vector<double> ms;
        for (int f = 0; f < 21; ++f) {
            if (!r.render_to_image(w, settings(), px, error)) return 1e9;
            ms.push_back(wa::render_stats(r).wake_build_ms * 1000.0);
        }
        return *std::min_element(ms.begin(), ms.end());
    };
    jage::test::timing_bound("twelve wake ribbons built and uploaded, the fastest of 21 frames", jage::test::Bound::Below, 100.0, "us", measure);
    JAGE_CHECK(wa::render_stats(r).wake_tracks == 12);
    wa::detach_renderer(r);
}

// Acceptance: the propeller's wash follows each sample's load, not the speed: a 110 m hull at rest under full load churns foam and
// turbulence astern within 60 m and none ahead (the same bits twice); at 4 m/s with the propeller stopped the waves and the lane stay and no wash foam.
JAGE_TEST(wake, the_wash_follows_the_propellers_load) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-load");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    // the hull's centre at x = 150 heading along +x: bow at 205, stern at 95
    const double stern = 95, bow = 205;
    std::vector<std::uint8_t> px;
    const auto region = [&](const Level& f, double x0, double x1, double z_half, std::uint32_t ch) {
        double m = 0;
        for (std::uint32_t r0 = 0; r0 < f.read.texels; ++r0) {
            if (std::fabs(f.z_of(r0)) > z_half) continue;
            for (std::uint32_t c = 0; c < f.read.texels; ++c)
                if (f.x_of(c) >= x0 && f.x_of(c) <= x1) m = std::max(m, std::fabs(static_cast<double>(f.at(c, r0, ch))));
        }
        return m;
    };
    wa::clear_wakes(w);
    wa::submit_wake(w, wa::steady_wake(150, 0, 90, 0, 0, 60, 100, 110, 11.4f, 0.85f, 1.0f, 1.0f));
    Level rest, again;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error) && wa::read_wake(r, 0, rest.read));
    JAGE_CHECK(r.render_to_image(w, settings(), px, error) && wa::read_wake(r, 0, again.read));
    const double foam_astern = region(rest, stern - 60, stern - 2, 8, 2), turbulence_astern = region(rest, stern - 60, stern - 2, 8, 3);
    const double foam_beyond = region(rest, stern - 200, stern - 120, 30, 2), foam_ahead = region(rest, bow + 1, bow + 60, 30, 2);
    std::printf("at rest under load: foam %.3f and turbulence %.3f within 60 m astern, foam %.4f 120 to 200 m astern, %.4f ahead; same bits %d\n", foam_astern, turbulence_astern, foam_beyond, foam_ahead, rest.read.rgba == again.read.rgba);
    JAGE_CHECK(foam_astern > 0.3 && turbulence_astern > 0.3 && foam_beyond < 1e-3 && foam_ahead < 1e-3 && rest.read.rgba == again.read.rgba);
    wa::clear_wakes(w);
    wa::submit_wake(w, wa::steady_wake(150, 0, 90, 4, 0, 60, 100, 110, 11.4f, 0.85f, 1.0f, 0.0f));
    Level coast;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error) && wa::read_wake(r, 0, coast.read));
    const double lane = region(coast, stern - 150, stern - 20, 6, 3);
    // a wash covers the water behind the stern; the lane's strands are thin lines: their mean stays low where a wash's would not
    const auto mean_foam = [&](const Level& f) {
        double sum = 0, count = 0;
        for (std::uint32_t r0 = 0; r0 < f.read.texels; ++r0) {
            if (std::fabs(f.z_of(r0)) > 6) continue;
            for (std::uint32_t c = 0; c < f.read.texels; ++c)
                if (f.x_of(c) >= stern - 40 && f.x_of(c) <= stern - 5) { sum += static_cast<double>(f.at(c, r0, 2)); count += 1; }
        }
        return sum / std::max(count, 1.0);
    };
    const double wash = mean_foam(coast), churned = mean_foam(rest);
    double slope = 0;
    for (std::size_t i = 0; i < coast.read.rgba.size(); i += 4) slope = std::max(slope, std::hypot(static_cast<double>(coast.read.rgba[i]), static_cast<double>(coast.read.rgba[i + 1])));
    std::printf("under way with the propeller stopped: mean foam %.3f 5 to 40 m astern (at rest under load %.3f), lane turbulence %.3f, largest slope %.3f\n", wash, churned, lane, slope);
    JAGE_CHECK(wash < 0.1 && wash < 0.25 * churned && lane > 0.3 && slope > 0.02);
    wa::detach_renderer(r);
}

// Low draws one level of 512 texels without mips in one pass a frame; a track out of the camera's view draws nothing and runs no
// pass, and the frame is the frame without it; at every tier the field stays the same bits twice.
JAGE_TEST(wake, low_draws_one_level_and_a_track_out_of_view_nothing) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-low");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    std::vector<std::uint8_t> a, b, none;
    JAGE_CHECK(r.render_to_image(w, settings(rn::WaterWeatherTier::Low), none, error) && r.render_to_image(w, settings(rn::WaterWeatherTier::Low), none, error));
    // in view: the launch through the camera's footprint
    wa::submit_wake(w, wa::steady_wake(20, 0, 90, 5.7f, 0, 60, 100, 12, 3.5f, 0.3f, 0.8f));
    JAGE_CHECK(r.render_to_image(w, settings(rn::WaterWeatherTier::Low), a, error));
    const std::uint32_t p0 = wa::render_stats(r).wake_passes;
    JAGE_CHECK(r.render_to_image(w, settings(rn::WaterWeatherTier::Low), b, error));
    const wa::RenderStats low = wa::render_stats(r);
    wa::WakeLevelRead fine, coarse, mip1;
    JAGE_CHECK(wa::read_wake(r, 0, fine) && !wa::read_wake(r, 1, coarse) && !wa::read_wake(r, 0, mip1, 1));
    std::printf("Low: %u level(s) bound, %u texels, %u pass(es) a frame, %u track(s); two frames equal %d\n", low.wake_levels, low.wake_texels, low.wake_passes - p0, low.wake_tracks, a == b);
    JAGE_CHECK(low.wake_levels == 1 && low.wake_texels == 512 && low.wake_passes - p0 == 1 && low.wake_tracks == 1 && a == b && a != none);
    // out of view: the same vessel 3 km away, at Low and at High
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
        wa::clear_wakes(w);
        JAGE_CHECK(r.render_to_image(w, settings(tier), none, error) && r.render_to_image(w, settings(tier), none, error));
        wa::submit_wake(w, wa::steady_wake(3000, 0, 90, 5.7f, 0, 60, 100, 12, 3.5f, 0.3f, 0.8f));
        const std::uint32_t before = wa::render_stats(r).wake_passes;
        JAGE_CHECK(r.render_to_image(w, settings(tier), a, error));
        const wa::RenderStats out = wa::render_stats(r);
        std::printf("tier %d, a track 3 km away: %u track(s) drawn, %u level(s), %u pass(es), the frame of no track %d\n", static_cast<int>(tier), out.wake_tracks, out.wake_levels, out.wake_passes - before, a == none);
        JAGE_CHECK(out.wake_tracks == 0 && out.wake_levels == 0 && out.wake_passes == before && r.water_frame().wake[0] == 0 && a == none);
    }
    wa::detach_renderer(r);
}

// The wake's tracks are collected by the cull projection: a track in view stays drawn over eight phases, and a reference frame shifted
// by half the image leaves out the track left of the view that its raster brings in.
JAGE_TEST(wake, the_tracks_in_view_follow_the_cull_projection_under_jitter) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-jitter");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    std::vector<std::uint8_t> px;
    const rn::RenderSettings s = settings();
    rn::RenderSettings padded = s;
    padded.aa_method = rn::AaMethod::Temporal;
    const auto tracks_at = [&](double x, const rn::RenderSettings& rs) {
        wa::clear_wakes(w);
        JAGE_CHECK(r.render_to_image(w, padded, px, error));
        wa::submit_wake(w, wa::steady_wake(x, 0, 0, 2.0f, 0, 5, 100, 6, 2.0f, 0.3f, 0.5f));
        JAGE_CHECK(r.render_to_image(w, padded, px, error));
        if (rs.reference_offset && !r.render_to_image(w, rs, px, error)) { std::printf("    the reference frame: %s\n", error.c_str()); JAGE_CHECK(false); }
        return wa::render_stats(r).wake_tracks;
    };
    // the nearest track left of the view that the frame leaves out: a shift of half the image (about 62 m) brings it into the raster
    double x = -60;
    while (x > -400 && tracks_at(x, padded) != 0) x -= 5;
    rn::RenderSettings shifted = s;
    shifted.reference_offset = true;
    shifted.reference_offset_pixels[0] = static_cast<float>(s.width) / 2;
    const std::uint32_t in_shift = tracks_at(x, shifted);
    wa::clear_wakes(w);
    wa::submit_wake(w, wa::steady_wake(0, 0, 0, 2.0f, 0, 5, 100, 6, 2.0f, 0.3f, 0.5f));
    rn::RenderSettings temporal = s;
    temporal.aa_method = rn::AaMethod::Temporal;
    std::uint32_t lowest = 0xFFFFFFFFu, highest = 0;
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(r.render_to_image(w, temporal, px, error));
        lowest = std::min(lowest, wa::render_stats(r).wake_tracks);
        highest = std::max(highest, wa::render_stats(r).wake_tracks);
    }
    std::printf("    the nearest track the frame leaves out lies at x = %.0f m; under a shift of half the image %u drawn; a track in view: %u to %u over eight phases\n", x, in_shift, lowest, highest);
    JAGE_CHECK(x > -400 && in_shift == 0 && lowest == 1 && highest == 1);
    wa::detach_renderer(r);
}

// Acceptance (the film's water, manual 37 "Wakes"): a loaded 110 x 11.4 m hull at 5 m/s: slopes 2 to 7 degrees beside it and 50 m from
// its track (printed beside the wind ripples'); crests 0.1 to 0.5 m and 0.05 to 0.35 m (the reference's 16 km/h bands times (18/16)^4).
JAGE_TEST(wake, a_loaded_hull_at_5_m_s_draws_the_references_slopes) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-film");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    const double U = 5, L = 110, B = 11.4, centre_x = 150, bow_x = centre_x + 0.5 * L, stern_x = centre_x - 0.5 * L;
    wa::submit_wake(w, wa::steady_wake(centre_x, 0, 90, static_cast<float>(U), 0, 60, 100, static_cast<float>(L), static_cast<float>(B), 0.85f, 0.6f));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    Level f;
    JAGE_CHECK(wa::read_wake(r, 0, f.read) && !f.read.rgba.empty());
    if (f.read.rgba.empty()) { wa::detach_renderer(r); return; }
    const std::uint32_t n = f.read.texels;
    const double texel = f.texel(), wavelength = 2 * kPi * U * U / 9.81;
    // a region's 95th percentile slope angle and its highest crest to trough: the slope along x summed into heights per row, the
    // range within each wavelength's window
    struct Region { double angle95 = 0, height = 0, height90 = 0; };
    const auto measure = [&](double x0, double x1, double y0, double y1) {
        std::vector<double> angles, heights;
        for (std::uint32_t row = 0; row < n; ++row) {
            const double y = std::fabs(f.z_of(row));
            if (y < y0 || y > y1) continue;
            std::vector<double> h;
            double sum = 0;
            for (std::uint32_t c = 0; c < n; ++c) {
                const double x = f.x_of(c);
                if (x < x0 - wavelength || x > x1 + wavelength) continue;
                sum += static_cast<double>(f.at(c, row, 0)) * texel;
                h.push_back(sum);
                if (x >= x0 && x <= x1) angles.push_back(std::atan(static_cast<double>(f.slope(c, row))) * 180.0 / kPi);
            }
            const auto window = static_cast<std::size_t>(wavelength / texel);
            double best = 0;
            for (std::size_t k = 0; k + window < h.size(); k += window / 4 + 1) {
                const auto [lo, hi] = std::minmax_element(h.begin() + static_cast<std::ptrdiff_t>(k), h.begin() + static_cast<std::ptrdiff_t>(k + window));
                best = std::max(best, *hi - *lo);
            }
            heights.push_back(best);
        }
        Region out;
        if (angles.empty() || heights.empty()) return out;
        std::sort(angles.begin(), angles.end());
        std::sort(heights.begin(), heights.end());
        out.angle95 = angles[angles.size() * 95 / 100];
        out.height = heights.back();
        out.height90 = heights[heights.size() * 9 / 10];
        return out;
    };
    const Region hull = measure(stern_x, bow_x, 0.5 * B + 1, 0.5 * B + 25);
    const Region astern = measure(bow_x - 250, bow_x - 140, 45, 55);
    // the lake's ripples in the film's 1.5 m/s wind: the two small cascades and the fine band (the smallest again, 0.55 and 0.45)
    e::World sky;
    const e::Entity we = sky.create<jage::weather::Weather>();
    jage::weather::Weather& wt = *sky.get<jage::weather::Weather>(we);
    wt.preset = jage::weather::WeatherPreset::Custom;
    wt.wind_speed = 1.5f;
    wa::Ocean calm;
    calm.preset = wa::OceanPreset::Calm;
    const wa::SeaState state = wa::sea_state(calm, jage::weather::resolve_quantized(wt, 0, 1000));
    double mss[3] = {0, 0, 0};
    const wa::Sampler band = wa::Sampler::full_band(state);
    for (const wa::Sampler::Mode& m : band.modes())
        mss[m.cascade] += (m.kx * m.kx + m.kz * m.kz) * (m.ar * m.ar + m.ai * m.ai + m.br * m.br + m.bi * m.bi) * m.weight;
    const double ripples = mss[1] + mss[2] * (1 + 0.55 * 0.55 + 0.45 * 0.45);
    const double ripple_rms = std::atan(std::sqrt(ripples)) * 180.0 / kPi;
    // a Gaussian slope's magnitude passes 1.73 times its rms in 5 percent of the surface
    const double ripple95 = std::atan(1.7308 * std::sqrt(ripples)) * 180.0 / kPi;
    std::printf("beside the hull: 95th percentile slope %.2f degrees, crest to trough %.3f m in the row of the 90th percentile, %.3f m the highest\n", hull.angle95, hull.height90, hull.height);
    std::printf("50 m from the track: 95th percentile slope %.2f degrees, crest to trough %.3f m in the row of the 90th percentile, %.3f m the highest\n", astern.angle95, astern.height90, astern.height);
    std::printf("the 1.5 m/s wind's ripples: slope variance %.5f (cascades 1 and 2 %.5f %.5f), rms slope %.2f degrees, 95th percentile %.2f\n", ripples, mss[1], mss[2], ripple_rms, ripple95);
    JAGE_CHECK(hull.angle95 >= 2 && hull.angle95 <= 7 && astern.angle95 >= 2 && astern.angle95 <= 7);
    JAGE_CHECK(hull.height90 >= 0.1 && hull.height90 <= 0.5 && astern.height90 >= 0.05 && astern.height90 <= 0.35);
    wa::detach_renderer(r);
}

// Acceptance: at Medium with the low surface detail the wake is Low's one level, and the lake's look gains reach it: the frame at
// wake_slope and wake_foam 3 differs from the frame at 1, and at 0 the frame is the frame of no slope and no foam.
JAGE_TEST(wake, medium_low_detail_draws_one_level_with_the_gains) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-low-detail");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    const e::Entity lake_entity = lake_world(w);
    rn::RenderSettings s = settings(rn::WaterWeatherTier::Medium);
    s.water_surface_detail = rn::WaterSurfaceDetail::Low;
    wa::submit_wake(w, wa::steady_wake(20, 0, 90, 5.7f, 0, 60, 100, 12, 3.5f, 0.3f, 0.8f));
    wa::Water* lake = w.get<wa::Water>(lake_entity);
    std::vector<std::uint8_t> one, three, zero;
    JAGE_CHECK(lake != nullptr && r.render_to_image(w, s, one, error) && r.render_to_image(w, s, one, error));
    const wa::RenderStats st = wa::render_stats(r);
    lake->wake_slope = lake->wake_foam = 3;
    JAGE_CHECK(r.render_to_image(w, s, three, error) && r.render_to_image(w, s, three, error));
    lake->wake_slope = lake->wake_foam = 0;
    JAGE_CHECK(r.render_to_image(w, s, zero, error) && r.render_to_image(w, s, zero, error));
    std::size_t differ = 0;
    for (std::size_t i = 0; i < one.size() && i < three.size(); ++i) differ += one[i] != three[i] ? 1u : 0u;
    std::printf("Medium, low surface detail: %u wake level(s), %u texels; gains 3 change %zu bytes of the frame\n", st.wake_levels, st.wake_texels, differ);
    JAGE_CHECK(st.wake_levels == 1 && st.wake_texels == 512 && differ > 100 && zero != one);
    wa::detach_renderer(r);
}

// Acceptance (the film's launch, manual 37 "Wakes"): a 14.9 x 4.08 m workboat at 4.17 m/s (Fl 0.34) carries a stern wave train
// of 0.2 to 0.35 m crest to trough in the first two transverse wavelengths behind the transom, its slopes above 2 degrees.
JAGE_TEST(wake, a_launch_at_fl_0_34_carries_a_stern_wave_train) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-launch");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    const double U = 4.17, L = 14.9, centre_x = 60, stern_x = centre_x - 0.5 * L, lambda = 2 * kPi * U * U / 9.81;
    wa::submit_wake(w, wa::steady_wake(centre_x, 0, 90, static_cast<float>(U), 0, 60, 100, static_cast<float>(L), 4.08f, 0.15f, 0.5f));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    Level f;
    JAGE_CHECK(wa::read_wake(r, 0, f.read) && !f.read.rgba.empty());
    if (f.read.rgba.empty()) { wa::detach_renderer(r); return; }
    const std::uint32_t n = f.read.texels;
    // the height along rows within half a beam of the centre line: the slope along x summed, its range behind the transom
    double highest = 0, steepest = 0;
    for (std::uint32_t row = 0; row < n; ++row) {
        if (std::fabs(f.z_of(row)) > 2.0) continue;
        double sum = 0, lo = 1e9, hi = -1e9;
        for (std::uint32_t c = n; c-- > 0;) {
            const double x = f.x_of(c);
            if (x > stern_x + 5 || x < stern_x - 2 * lambda) continue;
            sum -= static_cast<double>(f.at(c, row, 0)) * f.texel();
            if (x <= stern_x) { lo = std::min(lo, sum); hi = std::max(hi, sum); steepest = std::max(steepest, static_cast<double>(f.slope(c, row))); }
        }
        highest = std::max(highest, hi - lo);
    }
    const double angle = std::atan(steepest) * 180.0 / kPi;
    std::printf("launch at Fl %.2f: stern wave train %.3f m crest to trough within %.1f m of the transom, steepest %.2f degrees\n", U / std::sqrt(9.81 * L), highest, 2 * lambda, angle);
    JAGE_CHECK(highest >= 0.2 && highest <= 0.35 && angle > 2.0);
    wa::detach_renderer(r);
}

// An overhead sun reflected in a launch wake, sampled at 20 Hz in linear light.
JAGE_TEST(wake, a_narrow_crest_does_not_flash_the_sun_for_one_frame) {
    const auto dev = jage::test::create_native_device("water-wake-glint");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::link_water_components();
    rn::link_renderer_components();
    const auto lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    auto& water = *w.get<wa::Water>(lake);
    water.size = {1200, 2, 1200};
    water.roughness = 0.03f;
    water.foam = water.wake_foam = 0;
    const auto cam = w.create<Transform, rn::Camera>();
    w.get<Transform>(cam)->position = {0, 45, 0};
    w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(cam)->main = true;
    const auto sun = w.create<Transform, rn::Light>();
    w.get<Transform>(sun)->rotation = w.get<Transform>(cam)->rotation;
    w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*w.get<rn::Light>(sun), 3);
    std::vector<float> a, b, c;
    float flash = 0, peak = 0;
    for (int i = 0; i < 10; ++i) {
        const double t = i / 20.0;
        wa::clear_wakes(w);
        wa::submit_wake(w, wa::steady_wake(20 + 5.7 * t, 0, 90, 5.7f, 0, 60, 100 + t, 12, 3.5f, 0.3f, 0.8f));
        auto s = settings();
        s.time_seconds = 100 + t;
        const bool ok = r.render_to_float(w, s, c, error);
        JAGE_CHECK(ok && c.size() == 160 * 90 * 4);
        if (!ok || c.size() != 160 * 90 * 4) break;
        if (!a.empty()) {
            for (std::size_t j = 0; j < c.size(); j += 4) {
                flash = std::max(flash, b[j] - std::max(a[j], c[j]));
                peak = std::max(peak, b[j]);
            }
        }
        a.swap(b);
        b.swap(c);
    }
    std::printf("    wake: peak %.6f, flash %.6f\n", static_cast<double>(peak), static_cast<double>(flash));
    JAGE_CHECK(wa::render_stats(r).wake_tracks == 1 && peak > 1);
    JAGE_CHECK(flash < 180);
    wa::detach_renderer(r);
}

// Bug: the ribbons' upload buffers were one per renderer frame while each camera collects its own, so a second camera in the frame
// rewrote the vertices the first one's passes had yet to draw. No buffer serves two views within frames in flight plus one frames
JAGE_TEST(wake, two_cameras_in_a_frame_write_their_own_ribbon_buffers) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-two-cameras");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    // a target camera 400 m from the main camera, a track under each
    const std::uint64_t rt = r.create_render_texture("wake-second-view", 160, 90);
    const e::Entity second = w.create<Transform, rn::Camera>();
    w.get<Transform>(second)->position = {0, 60, 400};
    w.get<Transform>(second)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(second)->target_texture.id = rt;
    wa::submit_wake(w, wa::steady_wake(10, 0, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    wa::submit_wake(w, wa::steady_wake(10, 400, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    const std::size_t window = static_cast<std::size_t>(dev->frames_in_flight()) + 1;
    std::vector<std::vector<std::uint64_t>> frames;
    std::vector<std::uint8_t> px;
    for (std::size_t f = 0; f < 2 * window; ++f) {
        JAGE_CHECK(rt != 0 && r.render_to_image(w, settings(), px, error));
        frames.push_back(wa::render_stats(r).wake_buffers);
    }
    std::size_t views = 0, shared = 0;
    for (std::size_t f = 0; f < frames.size(); ++f) {
        views = std::max(views, frames[f].size());
        std::vector<std::uint64_t> seen;
        for (std::size_t g = f; g < f + window && g < frames.size(); ++g) seen.insert(seen.end(), frames[g].begin(), frames[g].end());
        std::sort(seen.begin(), seen.end());
        shared += static_cast<std::size_t>(seen.end() - std::unique(seen.begin(), seen.end()));
    }
    std::printf("%zu frames of two views: at most %zu views wrote ribbons a frame; buffers written twice within %zu frames: %zu\n", frames.size(), views, window, shared);
    JAGE_CHECK(views == 2 && shared == 0);
    for (const std::vector<std::uint64_t>& f : frames) JAGE_CHECK(f.size() == 2);
    wa::detach_renderer(r);
}

// Bug: the ring was keyed on the renderer's frames, while frames in flight are the device's: two Camera.Render calls in one device frame
// are two renderer frames, so a pair came round again while the device frame that wrote it could still be on the GPU
JAGE_TEST(wake, camera_renders_in_one_device_frame_write_their_own_ribbon_buffers) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-camera-render");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    // two cameras into render textures, 400 m apart, a track under each
    e::Entity cams[2];
    for (int c = 0; c < 2; ++c) {
        cams[c] = w.create<Transform, rn::Camera>();
        w.get<Transform>(cams[c])->position = {0, 60, 400.0f * static_cast<float>(c)};
        w.get<Transform>(cams[c])->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        w.get<rn::Camera>(cams[c])->target_texture.id = r.create_render_texture(c == 0 ? "wake-render-a" : "wake-render-b", 160, 90);
    }
    wa::submit_wake(w, wa::steady_wake(10, 0, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    wa::submit_wake(w, wa::steady_wake(10, 400, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    // per device frame the buffers both renders wrote
    const std::size_t window = static_cast<std::size_t>(dev->frames_in_flight()) + 1;
    std::vector<std::vector<std::uint64_t>> frames;
    for (std::size_t f = 0; f < 2 * window; ++f) {
        std::vector<std::uint64_t> written;
        dev->begin_frame();
        for (const e::Entity cam : cams) {
            JAGE_CHECK(r.render_camera(w, cam, settings()));
            for (const std::uint64_t b : wa::render_stats(r).wake_buffers)
                if (std::find(written.begin(), written.end(), b) == written.end()) written.push_back(b);
        }
        dev->end_frame();
        frames.push_back(written);
    }
    std::size_t shared = 0, fewest = 2;
    for (std::size_t f = 0; f < frames.size(); ++f) {
        fewest = std::min(fewest, frames[f].size());
        std::vector<std::uint64_t> seen;
        for (std::size_t g = f; g < f + window && g < frames.size(); ++g) seen.insert(seen.end(), frames[g].begin(), frames[g].end());
        std::sort(seen.begin(), seen.end());
        shared += static_cast<std::size_t>(seen.end() - std::unique(seen.begin(), seen.end()));
    }
    std::printf("%zu device frames of two Camera.Render calls: at least %zu buffers a device frame; buffers written twice within %zu device frames: %zu\n", frames.size(), fewest, window, shared);
    JAGE_CHECK(fewest == 2 && shared == 0);
    wa::detach_renderer(r);
}

// The rings of views a device frame no longer has are given back at the next trim (every 120 device frames), and a field without
// tracks for 120 device frames gives back its textures and every buffer.
JAGE_TEST(wake, rings_are_trimmed_after_views_drop_and_released_when_idle) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-trim");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    const std::uint64_t rt = r.create_render_texture("wake-trim-view", 160, 90);
    const e::Entity second = w.create<Transform, rn::Camera>();
    w.get<Transform>(second)->position = {0, 60, 400};
    w.get<Transform>(second)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(second)->target_texture.id = rt;
    wa::submit_wake(w, wa::steady_wake(10, 0, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    wa::submit_wake(w, wa::steady_wake(10, 400, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    const std::uint32_t ring = 2 * (dev->frames_in_flight() + 1);
    std::vector<std::uint8_t> px;
    std::size_t frames = 0;
    for (; frames < 8; ++frames) JAGE_CHECK(rt != 0 && r.render_to_image(w, settings(), px, error));
    const std::uint32_t two = wa::render_stats(r).wake_ring_buffers;
    w.destroy(second);
    // the first trim's window holds the two-view frames, the second's only one view
    for (; frames < 240; ++frames) JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    const wa::RenderStats one = wa::render_stats(r);
    wa::clear_wakes(w);
    std::uint32_t held_120 = 0;
    bool textures_120 = false;
    for (std::size_t f = 1; f <= 121; ++f) {
        JAGE_CHECK(r.render_to_image(w, settings(), px, error));
        if (f == 120) { held_120 = wa::render_stats(r).wake_ring_buffers; textures_120 = wa::render_stats(r).wake_textures; }
    }
    const wa::RenderStats idle = wa::render_stats(r);
    std::printf("ring buffers: %u with two views, %u after 232 device frames of one view (a ring: %u), %u and textures %d after 120 device frames without tracks, %u and textures %d after 121\n",
                two, one.wake_ring_buffers, ring, held_120, textures_120 ? 1 : 0, idle.wake_ring_buffers, idle.wake_textures ? 1 : 0);
    JAGE_CHECK(two == 2 * ring && one.wake_ring_buffers == ring && one.wake_tracks == 1 && one.wake_buffers.size() == 1);
    JAGE_CHECK(held_120 == ring && textures_120 && idle.wake_ring_buffers == 0 && !idle.wake_textures);
    wa::detach_renderer(r);
}

// Bug: Camera.Render without an open device frame (edit-mode tools and headless tests) leaves the device frame index unchanged, adding a view ring per call.
// Repeated calls outside a device frame wait for the GPU (wait_idle) and reuse view 0's slot with no growth, and the next open frame uses another ring without waiting.
JAGE_TEST(wake, camera_renders_without_a_device_frame_keep_rings_bounded) {
    struct WaitIdleCountingDevice final : public jage::rhi::testing::ForwardingDevice {
        WaitIdleCountingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps)
            : ForwardingDevice(std::move(inner), "water-wake-wait-idle-counting"), caps_(std::move(caps)) {}
        const jage::rhi::Capabilities& capabilities() const noexcept override { return caps_; }
        void wait_idle() override { ++wait_idles; ForwardingDevice::wait_idle(); }
        std::uint32_t wait_idles = 0;
        jage::rhi::Capabilities caps_;
    };
    std::unique_ptr<jage::rhi::Device> native = jage::test::create_native_device("water-wake-no-device-frame");
    if (!native) return;
    const jage::rhi::Capabilities caps = native->capabilities();
    WaitIdleCountingDevice dev(std::move(native), caps);
    rn::Renderer r(dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    wa::submit_wake(w, wa::steady_wake(10, 0, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    wa::submit_wake(w, wa::steady_wake(10, 400, 90, 5, 0, 10, 100, 40, 8, 0.5f, 0.6f));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    // two cameras into render textures, 400 m apart, a track under each
    e::Entity cams[2];
    for (int c = 0; c < 2; ++c) {
        cams[c] = w.create<Transform, rn::Camera>();
        w.get<Transform>(cams[c])->position = {0, 60, 400.0f * static_cast<float>(c)};
        w.get<Transform>(cams[c])->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        w.get<rn::Camera>(cams[c])->target_texture.id = r.create_render_texture(c == 0 ? "wake-noframe-a" : "wake-noframe-b", 160, 90);
    }
    const std::uint32_t ring = 2 * (dev.frames_in_flight() + 1);
    const std::uint64_t frame_before = dev.frame_index();
    constexpr std::size_t kCalls = 20;
    std::uint32_t first_buffers = 0, peak_buffers = 0;
    std::size_t peak_frame_buffers = 0;
    bool flat_after_first = true;
    const std::uint32_t waits_before = dev.wait_idles;
    for (std::size_t n = 0; n < kCalls; ++n) {
        JAGE_CHECK(r.render_camera(w, cams[n & 1u], settings()));
        const wa::RenderStats st = wa::render_stats(r);
        if (n == 0) first_buffers = st.wake_ring_buffers;
        else if (st.wake_ring_buffers != first_buffers) flat_after_first = false;
        peak_buffers = std::max(peak_buffers, st.wake_ring_buffers);
        peak_frame_buffers = std::max(peak_frame_buffers, st.wake_buffers.size());
    }
    const std::uint32_t waits_outside = dev.wait_idles - waits_before;
    const wa::RenderStats after_outside = wa::render_stats(r);
    const std::uint64_t last_outside = after_outside.wake_buffers.empty() ? 0 : after_outside.wake_buffers.back();
    // opening a device frame right after must not rewrite the buffer the last outside call submitted and must not wait in wake
    const std::uint32_t waits_before_open = dev.wait_idles;
    dev.begin_frame();
    JAGE_CHECK(r.render_camera(w, cams[0], settings()));
    const wa::RenderStats in_open = wa::render_stats(r);
    dev.end_frame();
    const std::uint32_t waits_in_open = dev.wait_idles - waits_before_open;
    const std::uint64_t opened_buf = in_open.wake_buffers.size() >= 2 ? in_open.wake_buffers.back() : 0;
    std::printf("%zu Camera.Render calls without a device frame (frame %llu): first %u, peak %u (one ring: %u), flat %d, peak frame buffers %zu, wait_idles outside %u (open frame %u); open frame wrote distinct buffer %d\n",
                kCalls, static_cast<unsigned long long>(frame_before), first_buffers, peak_buffers, ring, flat_after_first ? 1 : 0, peak_frame_buffers, waits_outside, waits_in_open, (opened_buf != 0 && opened_buf != last_outside) ? 1 : 0);
    JAGE_CHECK(dev.frame_index() == frame_before + 1);
    JAGE_CHECK(first_buffers > 0 && flat_after_first && peak_buffers <= ring && peak_frame_buffers == 1 && after_outside.wake_ring_buffers == first_buffers);
    JAGE_CHECK(waits_outside >= kCalls - 1 && waits_in_open == 0);
    JAGE_CHECK(last_outside != 0 && opened_buf != 0 && opened_buf != last_outside);
    wa::detach_renderer(r);
}

// Bug: seen steeply from close above, a wake's crests took the pale tone meant for views from far. The wake's lift of the picture with its
// own foam at 0, over its arm 100 m behind the bow: none from 5 and 40 m up, a tone from 120 m up, the same at twice the lines
JAGE_TEST(wake, a_steep_view_from_close_above_takes_no_crest_tone) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-steep-tone");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    wa::Water& water = *w.get<wa::Water>(lake_world(w));
    water.size = {4000, 2, 4000};
    water.wake_foam = 0;
    water.detail = 0;  // a wake calms the fine ripples, which moves the tone by itself
    e::Entity cam;
    e::Query cameras(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
    for (e::ChunkView& v : cameras.chunks()) if (v.count > 0) cam = v.entities()[0];
    w.get<rn::Camera>(cam)->fov = 60;
    const auto luma = [&](float height, rn::WaterWeatherTier tier, std::uint32_t lines = 256) {
        w.get<Transform>(cam)->position = {105, height, 35.4f};
        rn::RenderSettings s = settings(tier);
        s.width = s.height = lines;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(w, s, px, error) && r.render_to_image(w, s, px, error) && px.size() == std::size_t{lines} * lines * 4);
        double sum = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) sum += 0.2126 * px[i] + 0.7152 * px[i + 1] + 0.0722 * px[i + 2];
        return sum / (static_cast<double>(lines) * lines);
    };
    const auto high = rn::WaterWeatherTier::High, low = rn::WaterWeatherTier::Low;
    const double open[6] = {luma(5, high), luma(5, low), luma(120, high), luma(120, high, 512), luma(40, high), luma(40, high, 512)};
    wa::submit_wake(w, wa::steady_wake(150, 0, 90, 5, 0, 120, 100, 110, 11.4f, 0.85f, 1, 0.6f));
    const double close_high = luma(5, high) - open[0], close_low = luma(5, low) - open[1], above = luma(120, high) - open[2], finer = luma(120, high, 512) - open[3];
    const double mid = luma(40, high) - open[4], mid_finer = luma(40, high, 512) - open[5];
    std::printf("    the crests' tone, of 255: 5 m up High %.3f and Low %.3f, 40 m up High %.3f, at 512 lines %.3f, 120 m up High %.3f, at 512 lines %.3f\n", close_high, close_low, mid, mid_finer, above, finer);
    JAGE_CHECK(above > 0.6 && std::fabs(close_high) < 0.3 && std::fabs(close_low) < 0.3 && std::fabs(finer - above) < 0.15 * above);
    JAGE_CHECK(std::fabs(mid) < 0.3 && std::fabs(mid_finer) < 0.3);
    wa::detach_renderer(r);
}

namespace {
// the fine level's height (read_wake level 2) at a world point, bilinear between texel centres
double level_height(const wa::WakeLevelRead& h, double x, double z) {
    const double n = h.texels, texel = static_cast<double>(h.extent) / n;
    const double u = (x - (h.centre_x - 0.5 * static_cast<double>(h.extent))) / texel - 0.5, v = ((h.centre_z + 0.5 * static_cast<double>(h.extent)) - z) / texel - 0.5;
    const double fu = std::floor(u), fv = std::floor(v), a = u - fu, b = v - fv;
    const auto at = [&](double c, double r) {
        const auto ci = static_cast<std::uint32_t>(std::clamp(c, 0.0, n - 1)), ri = static_cast<std::uint32_t>(std::clamp(r, 0.0, n - 1));
        return static_cast<double>(h.rgba[std::size_t{ri} * h.texels + ci]);
    };
    return (1 - b) * ((1 - a) * at(fu, fv) + a * at(fu + 1, fv)) + b * ((1 - a) * at(fu, fv + 1) + a * at(fu + 1, fv + 1));
}
// a vessel of 40 m at 5 m/s passing 6 m beside the point under the camera, 30 s of track
wa::WakeTrack passing(double x, double z) { return wa::steady_wake(x, z, 90, 5, 0, 30, 100, 40, 8, 0.6f, 0.6f); }
}  // namespace

// Acceptance (R7): the pre-pass's surface lies at the fine level's height at the patch's vertices, interpolated over its triangles,
// within 3 mm, in the 0.5 m cells near the camera and in the 1 m cells beyond, and near the camera within 0.1 m of the field between them
JAGE_TEST(wake, a_lakes_vertices_take_the_wakes_height_near_a_source) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-displacement");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    wa::submit_wake(w, passing(-6, 6));
    std::vector<std::uint8_t> px;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    const wa::RenderStats st = wa::render_stats(r);
    wa::WakeLevelRead h;
    std::vector<float> depth;
    std::uint32_t dw = 0, dh = 0;
    JAGE_CHECK(st.wake_patches == 1 && wa::read_wake(r, 2, h) && wa::read_front_depth(r, depth, dw, dh) && dw == 160 && dh == 90);
    if (h.rgba.empty() || depth.size() < std::size_t{dw} * dh) return;
    // the patch's vertices: lines every 0.5 m to 24 m on both axes, every 1 m from there to 48 m
    const auto mesh_height = [&](double x, double z, double c) {
        const double fx = (x + 600.0) / c, fz = (z + 600.0) / c, i = std::floor(fx), j = std::floor(fz), a = fx - i, b = fz - j;
        const auto v = [&](double di, double dj) { return level_height(h, -600.0 + (i + di) * c, -600.0 + (j + dj) * c); };
        return a + b <= 1 ? v(0, 0) + a * (v(1, 0) - v(0, 0)) + b * (v(0, 1) - v(0, 0)) : v(1, 1) + (1 - a) * (v(0, 1) - v(1, 1)) + (1 - b) * (v(1, 0) - v(1, 1));
    };
    // the camera 60 m over (0, 0) looks straight down, a vertical field of view of 60 degrees: image right is +x, down is +z
    const double t = std::tan(30.0 * kPi / 180.0);
    double worst = 0, largest = 0, field = 0, outer_worst = 0, outer_field = 0;
    std::uint32_t used = 0, outer = 0;
    for (std::uint32_t y = 0; y < dh; ++y)
        for (std::uint32_t x = 0; x < dw; ++x) {
            const double d = static_cast<double>(depth[std::size_t{y} * dw + x]);
            const double wx = (x + 0.5 - dw / 2.0) / (dh / 2.0) * t * d, wz = (y + 0.5 - dh / 2.0) / (dh / 2.0) * t * d;
            const double from = std::max(std::fabs(wx), std::fabs(wz)), got = 60.0 - d;
            // a cell beside the 24 m line takes the vertices of both sizes
            if (from > 25.5 && from < 39) {
                outer_worst = std::max(outer_worst, std::fabs(got - mesh_height(wx, wz, 1)));
                outer_field = std::max(outer_field, std::fabs(got - level_height(h, wx, wz)));
                ++outer;
            }
            if (from > 23.5) continue;
            worst = std::max(worst, std::fabs(got - mesh_height(wx, wz, 0.5)));
            field = std::max(field, std::fabs(got - level_height(h, wx, wz)));
            largest = std::max(largest, std::fabs(level_height(h, wx, wz)));
            ++used;
        }
    std::printf("%u patch vertices; %u pixels within 23.5 m: largest wake height %.4f m; the surface against the height at the vertices %.4f m, against the field between them %.4f m\n", st.wake_patch_vertices, used, largest, worst, field);
    std::printf("%u pixels from 25.5 to 39 m: against the height at the vertices %.4f m, against the field %.4f m\n", outer, outer_worst, outer_field);
    JAGE_CHECK(used > 1000 && largest > 0.02 && worst < 0.003 && field < 0.1 && outer > 1000 && outer_worst < 0.003);
    wa::detach_renderer(r);
}

// A Flat world keeps its wakes in world coordinates: a lake far out takes the wake's height as one at zero does, wherever the origin stands
JAGE_TEST(wake, a_lake_far_out_in_a_flat_world_takes_the_wakes_height) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-far-out");
    if (!dev) return;
    std::vector<float> depth[2];
    std::uint32_t patches[2] = {};
    for (const bool far : {false, true}) {
        rn::Renderer r(*dev);
        std::string error;
        JAGE_CHECK(r.init(error));
        wa::attach_renderer(r);
        e::World w;
        lake_world(w);
        const double x = far ? 700'000.0 : 0.0, z = far ? -300'000.0 : 0.0;
        if (far) {
            jage::scene::SceneOrigin* o = w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
            o->space = jage::scene::WorldSpace::Flat;
            o->ecef = {x, 0, z};
        }
        wa::submit_wake(w, passing(x - 6, z + 6));
        std::vector<std::uint8_t> px;
        for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(w, settings(), px, error));
        patches[far ? 1 : 0] = wa::render_stats(r).wake_patches;
        std::uint32_t dw = 0, dh = 0;
        JAGE_CHECK(wa::read_front_depth(r, depth[far ? 1 : 0], dw, dh));
        wa::detach_renderer(r);
    }
    JAGE_CHECK(!depth[0].empty() && depth[0].size() == depth[1].size());
    float height = 0, apart = 0;
    for (std::size_t i = 0; i < std::min(depth[0].size(), depth[1].size()); ++i) {
        height = std::max(height, std::fabs(60.0f - depth[0][i]));
        apart = std::max(apart, std::fabs(depth[1][i] - depth[0][i]));
    }
    std::printf("patches %u at zero and %u far out, the wake up to %.4f m high, the two surfaces at most %.4f m apart\n", patches[0], patches[1], static_cast<double>(height), static_cast<double>(apart));
    JAGE_CHECK(patches[0] == 1 && patches[1] == 1 && height > 0.02f && apart < 0.003f);
}

// Acceptance (R7): the wake's height moves a lake's patch alone: a river 0.9 m over the lake lies level under a passing wake
JAGE_TEST(wake, a_river_in_a_lake_is_not_raised_by_the_wake) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-river");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    jage::spline::link_spline_components();
    const e::Entity river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<Transform>(river)->position = {0, 0.9f, 0};
    w.get<jage::spline::Spline>(river)->points = {{0, 0, -80}, {0, 0, 80}};
    w.get<jage::spline::SplineSweep>(river)->profile = {{-20, 0}, {0, 0}, {20, 0}};
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    wa::submit_wake(w, passing(-6, 6));
    std::vector<std::uint8_t> px;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(w, settings(), px, error));
    const wa::RenderStats st = wa::render_stats(r);
    wa::WakeLevelRead h;
    std::vector<float> depth;
    std::uint32_t dw = 0, dh = 0;
    JAGE_CHECK(st.wake_patches == 1 && wa::read_wake(r, 2, h) && wa::read_front_depth(r, depth, dw, dh) && dw == 160 && dh == 90);
    if (h.rgba.empty() || depth.size() < std::size_t{dw} * dh) return;
    // the camera 60 m over (0, 0) looks straight down with a vertical field of view of 60 degrees
    const double t = std::tan(30.0 * kPi / 180.0);
    double worst = 0, wake = 0;
    std::uint32_t used = 0;
    for (std::uint32_t y = 0; y < dh; ++y)
        for (std::uint32_t x = 0; x < dw; ++x) {
            const double d = static_cast<double>(depth[std::size_t{y} * dw + x]);
            const double wx = (x + 0.5 - dw / 2.0) / (dh / 2.0) * t * d, wz = (y + 0.5 - dh / 2.0) / (dh / 2.0) * t * d;
            if (std::fabs(wx) > 18) continue;
            worst = std::max(worst, std::fabs(60.0 - d - 0.9));
            wake = std::max(wake, std::fabs(level_height(h, wx, wz)));
            ++used;
        }
    std::printf("%u pixels of the river: wake height up to %.4f m, the river off its level by at most %.5f m\n", used, wake, worst);
    JAGE_CHECK(used > 1000 && wake > 0.02 && worst < 0.002);
    jage::spline::release(w);
    wa::detach_renderer(r);
}

// Acceptance (R7, R8): a lake's mesh is refined only near a source: none without a track or with the only track 5 km off, a patch
// of cells of at most 0.5 m with one passing beside the camera, and with the tracks gone the frame of before to the bit
JAGE_TEST(wake, a_lakes_mesh_is_refined_only_near_a_source) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-refinement");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    std::vector<std::uint8_t> before, far, near, after;
    JAGE_CHECK(r.render_to_image(w, settings(), before, error) && r.render_to_image(w, settings(), before, error));
    const wa::RenderStats none = wa::render_stats(r);
    wa::submit_wake(w, passing(5000, 0));
    JAGE_CHECK(r.render_to_image(w, settings(), far, error));
    const wa::RenderStats off = wa::render_stats(r);
    wa::clear_wakes(w);
    wa::submit_wake(w, passing(-6, 6));
    JAGE_CHECK(r.render_to_image(w, settings(), near, error));
    const wa::RenderStats on = wa::render_stats(r);
    wa::clear_wakes(w);
    JAGE_CHECK(r.render_to_image(w, settings(), after, error));
    const wa::RenderStats gone = wa::render_stats(r);
    std::printf("patches: no track %u, a track 5 km off %u, one passing %u (%u vertices), the tracks gone %u; the frame after equals the one before: %d\n", none.wake_patches, off.wake_patches, on.wake_patches, on.wake_patch_vertices, gone.wake_patches, after == before);
    JAGE_CHECK(none.wake_patches == 0 && off.wake_patches == 0 && on.wake_patches == 1 && on.wake_patch_vertices > 10000 && gone.wake_patches == 0 && after == before);
    wa::detach_renderer(r);
}

namespace {
// a tier's patch mesh where the vertex shader puts it on a lake (lake_patch_point of water_wake_field.slang), the vertices within the
// patch marked by uv1 (-1, weight)
jage::water::detail::LakeMesh placed_lake(const Transform& t, const wa::Water& lake, double x, double z, float radius) {
    namespace d = jage::water::detail;
    d::LakePatch p;
    if (!d::lake_patch(t, lake, x, z, radius, p)) return {};
    d::LakePatchMesh made = d::lake_patch_mesh(radius);
    made.mesh.indices.resize(d::lake_patch_indices(made.levels, p));
    for (jage::renderer::GpuVertex& v : made.mesh.vertices) {
        const float ax = std::clamp(v.px, p.sides[0], p.sides[1]), az = std::clamp(v.pz, p.sides[2], p.sides[3]);
        const float rim = p.radius - std::max(std::fabs(ax), std::fabs(az)), side = std::min({ax - p.sides[0], p.sides[1] - ax, az - p.sides[2], p.sides[3] - az});
        v.px = p.centre.x + p.x.x * ax + p.z.x * az;
        v.py = p.centre.y + p.x.y * ax + p.z.y * az;
        v.pz = p.centre.z + p.x.z * ax + p.z.z * az;
        v.u0 = p.uv[0] + ax * p.uv[2];
        v.v0 = p.uv[1] + az * p.uv[3];
        v.u1 = rim >= 0 ? -1.0f : 0.0f;
        v.v1 = std::clamp(std::min(rim, side) / 8.0f, 0.0f, 1.0f);
    }
    return std::move(made.mesh);
}
// edges of a lake mesh that one triangle alone uses off the lake's outline, or more than two use: a T-junction or an overlap leaves one
std::size_t unshared_edges(const jage::water::detail::LakeMesh& m, double half_x, double half_z) {
    std::unordered_map<std::uint64_t, int> uses;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3)
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t a = m.indices[t + static_cast<std::size_t>(e)], b = m.indices[t + static_cast<std::size_t>((e + 1) % 3)];
            ++uses[(std::uint64_t{std::min(a, b)} << 32) | std::max(a, b)];
        }
    const auto rim = [&](const jage::renderer::GpuVertex& v, int side) {
        return side < 2 ? std::fabs(static_cast<double>(v.px) - (side == 0 ? -half_x : half_x)) < 1e-3 : std::fabs(static_cast<double>(v.pz) - (side == 2 ? -half_z : half_z)) < 1e-3;
    };
    std::size_t bad = 0;
    for (const auto& [edge, n] : uses) {
        const jage::renderer::GpuVertex& a = m.vertices[edge >> 32];
        const jage::renderer::GpuVertex& b = m.vertices[edge & 0xFFFFFFFFu];
        bool outline = false;
        for (int side = 0; side < 4; ++side) outline = outline || (rim(a, side) && rim(b, side));
        bad += n > 2 || (n == 1 && !outline) ? 1u : 0u;
    }
    return bad;
}
// the largest extent (metres) along the lake's axes of the triangles whose vertices all lie within `reach` of the point on both axes
double longest_cell(const jage::water::detail::LakeMesh& m, const jage::water::detail::LakePatch& p, double reach) {
    double longest = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        double lo[2] = {1e30, 1e30}, hi[2] = {-1e30, -1e30};
        for (std::size_t k = 0; k < 3; ++k) {
            const jage::renderer::GpuVertex& v = m.vertices[m.indices[t + k]];
            const double dx = static_cast<double>(v.px - p.centre.x), dz = static_cast<double>(v.pz - p.centre.z);
            const double at[2] = {dx * static_cast<double>(p.x.x) + dz * static_cast<double>(p.x.z), dx * static_cast<double>(p.z.x) + dz * static_cast<double>(p.z.z)};
            for (int a = 0; a < 2; ++a) { lo[a] = std::min(lo[a], at[a]); hi[a] = std::max(hi[a], at[a]); }
        }
        if (std::max({-lo[0], -lo[1], hi[0], hi[1]}) <= reach + 1e-2) longest = std::max({longest, hi[0] - lo[0], hi[1] - lo[1]});
    }
    return longest;
}
// the area the triangles cover (square metres) and the area of those that face the other way than most
std::pair<double, double> covered(const jage::water::detail::LakeMesh& m) {
    double way[2] = {0, 0};
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        const jage::renderer::GpuVertex &a = m.vertices[m.indices[t]], &b = m.vertices[m.indices[t + 1]], &c = m.vertices[m.indices[t + 2]];
        const double area = 0.5 * (static_cast<double>(b.pz - a.pz) * static_cast<double>(c.px - a.px) - static_cast<double>(b.px - a.px) * static_cast<double>(c.pz - a.pz));
        way[area < 0 ? 1 : 0] += std::fabs(area);
    }
    return {std::max(way[0], way[1]), std::min(way[0], way[1])};
}
}  // namespace

// Bug: cells of two sizes met in T-junctions. Every edge inside the lake is shared by exactly two
// triangles, and the pre-pass over the patch's border has no pixel without water for cameras across a 4 m step
JAGE_TEST(wake, a_lakes_patch_border_has_no_t_junction_and_no_hole) {
    namespace d = jage::water::detail;
    wa::link_water_components();
    Transform t;
    t.position = {0, -1, 0};
    wa::Water lake;
    lake.size = {1200, 2, 1200};
    std::size_t bad = 0;
    for (const auto& [x, z] : {std::pair{0.0, 0.0}, std::pair{1.3, -2.1}, std::pair{23.7, 41.9}, std::pair{-590.0, 597.0}}) {
        const d::LakeMesh m = placed_lake(t, lake, x, z, 48);
        const std::size_t here = unshared_edges(m, 600, 600);
        std::printf("camera at (%.1f, %.1f): %zu vertices, %zu edges off the outline used by one triangle or more than two\n", x, z, m.vertices.size(), here);
        bad += here;
    }
    JAGE_CHECK(bad == 0);
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-border");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    wa::submit_wake(w, passing(-6, 6));
    e::Entity cam{};
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) if (v.count > 0) cam = v.entities()[0];
    }
    rn::RenderSettings s = settings();
    s.width = 640;
    s.height = 360;
    std::size_t holes = 0, pixels = 0;
    std::vector<std::uint8_t> px;
    for (const float dx : {0.0f, 0.37f, 1.91f, 3.3f}) {
        w.get<Transform>(cam)->position = {dx, 60, 0.61f * dx};
        JAGE_CHECK(r.render_to_image(w, s, px, error) && r.render_to_image(w, s, px, error));
        std::vector<float> depth;
        std::uint32_t dw = 0, dh = 0;
        JAGE_CHECK(wa::render_stats(r).wake_patches == 1 && wa::read_front_depth(r, depth, dw, dh));
        for (const float v : depth) holes += v > 1e29f ? 1u : 0u;
        pixels += depth.size();
    }
    std::printf("%zu pre-pass pixels over the patch and its border at 640 x 360, four cameras: %zu without water\n", pixels, holes);
    JAGE_CHECK(pixels > 0 && holes == 0);
    wa::detach_renderer(r);
}

// Bug: the displacement marker was a vertex's uv1 alone, so a scene's own mesh with the water material and uv1 (-1, 1) rose with the
// wake in the colour pass while the pre-pass, which draws only the water renderer's bodies, kept it flat
JAGE_TEST(wake, a_scene_mesh_with_the_water_material_is_not_displaced) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-scene-mesh");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    wa::submit_wake(w, passing(-6, 6));
    jage::assets::MeshPrimitive plain = rn::make_plane(1, 40), marked = plain;
    plain.uv1.assign(plain.positions.size(), {0, 0});
    marked.uv1.assign(marked.positions.size(), {-1, 1});
    const std::uint32_t plain_mesh = r.meshes().add_primitive("wake-test/plain-plane", plain), marked_mesh = r.meshes().add_primitive("wake-test/marked-plane", marked);
    rn::RuntimeMaterial wm(rn::kJageWater);
    JAGE_CHECK(wm.set_int("_Kind", 1) && wm.set_int("_WakeField", 1) && wm.set_color("_DeepColor", {0.6f, 0.1f, 0.1f, 1}));
    const std::uint64_t mat = r.create_material("wake-test/scene-water", wm);
    const e::Entity x = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(x)->position = {-4, 0.8f, 4};
    w.get<Transform>(x)->scale = {20, 1, 20};
    rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(x);
    mr->mesh.id = 9300001;
    mr->material.id = mat;
    std::vector<std::uint8_t> a, b;
    r.bind_mesh(mr->mesh.id, plain_mesh);
    JAGE_CHECK(r.render_to_image(w, settings(), a, error) && r.render_to_image(w, settings(), a, error));
    r.bind_mesh(mr->mesh.id, marked_mesh);
    JAGE_CHECK(r.render_to_image(w, settings(), b, error) && r.render_to_image(w, settings(), b, error));
    std::size_t differ = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) differ += a[i] != b[i] ? 1u : 0u;
    std::printf("a scene plane with the water material 0.8 m over the lake beside a passing vessel: uv1 (-1, 1) against (0, 0), %zu bytes differ (wake patches %u)\n", differ, wa::render_stats(r).wake_patches);
    JAGE_CHECK(mat != 0 && a.size() == b.size() && differ == 0 && wa::render_stats(r).wake_patches == 1);
    wa::detach_renderer(r);
}

// Bug: the lake's mesh was cached per body while the patch is per view, so two cameras in different 4 m steps rebuilt it in every view.
// Two cameras 400 m apart draw the same mesh, each about itself
JAGE_TEST(wake, two_cameras_draw_one_patch_mesh) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-patch-cache");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    const std::uint64_t rt = r.create_render_texture("wake-patch-second", 160, 90);
    const e::Entity second = w.create<Transform, rn::Camera>();
    w.get<Transform>(second)->position = {0, 60, 400};
    w.get<Transform>(second)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    w.get<rn::Camera>(second)->target_texture.id = rt;
    wa::submit_wake(w, passing(-6, 6));
    wa::submit_wake(w, passing(-6, 406));
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 10; ++f) JAGE_CHECK(rt != 0 && r.render_to_image(w, settings(), px, error));
    const wa::RenderStats st = wa::render_stats(r);
    std::printf("two cameras 400 m apart, ten frames: %u patch meshes made, %u drawn in the last view\n", st.wake_patch_builds, st.wake_patches);
    JAGE_CHECK(st.wake_patch_builds == 1 && st.wake_patches == 1);
    wa::detach_renderer(r);
}

// Bug: the coarse grid's 64 cells capped the cuts, so a 9000 m lake had patch cells of 2.2 m. On any lake the cells are at most 0.5 m
// near the patch's centre and 1 m to its border, the mesh covers the lake once, and each tier's mesh has its stated size
JAGE_TEST(wake, a_patch_covers_any_lake_once_with_fine_cells_near_the_camera) {
    namespace d = jage::water::detail;
    wa::link_water_components();
    struct Case { const char* name; jage::schema::Vec3 size, scale; jage::schema::Quat rotation; double x, z; };
    const Case cases[] = {{"9000 x 400 m", {9000, 2, 400}, {1, 1, 1}, {0, 0, 0, 1}, 1234.5, 77.3},
                          {"1200 x 300 m scaled 4 along z", {1200, 2, 300}, {1, 1, 4}, {0, 0, 0, 1}, 10.3, 20.1},
                          {"1200 x 1200 m scaled 4 along z", {1200, 2, 1200}, {1, 1, 4}, {0, 0, 0, 1}, -7.7, 913.4},
                          {"300 x 1200 m scaled 4 along x, turned 30 degrees", {300, 2, 1200}, {4, 1, 1}, {0, 0.25881905f, 0, 0.96592583f}, -51.2, 133.0}};
    for (const Case& c : cases) {
        Transform t;
        t.scale = c.scale;
        t.rotation = c.rotation;
        wa::Water lake;
        lake.size = c.size;
        const d::LakeMesh m = placed_lake(t, lake, c.x, c.z, 48);
        d::LakePatch p;
        JAGE_CHECK(d::lake_patch(t, lake, c.x, c.z, 48, p));
        const double near_cell = longest_cell(m, p, 24), far_cell = longest_cell(m, p, 48);
        const double off = std::hypot(static_cast<double>(p.centre.x) - c.x, static_cast<double>(p.centre.z) - c.z);
        const double area = static_cast<double>(c.size.x) * static_cast<double>(c.scale.x) * static_cast<double>(c.size.z) * static_cast<double>(c.scale.z);
        const auto [once, back] = covered(m);
        std::printf("%s: cells of at most %.4f m to 24 m and %.4f m to 48 m, the centre %.3f m from the camera, %.0f of %.0f square metres covered, %.3f turned over\n", c.name, near_cell, far_cell, off, once, area, back);
        JAGE_CHECK(near_cell > 0.49 && near_cell <= 0.501 && far_cell > 0.99 && far_cell <= 1.002 && off <= 2.83 && std::fabs(once - area) < 1e-4 * area && back < 1e-4 * area);
    }
    Transform t;
    wa::Water lake;
    lake.size = {1200, 2, 1200};
    const d::LakeMesh m = placed_lake(t, lake, 0, 0, 48);
    float at_44 = -1;
    for (const jage::renderer::GpuVertex& v : m.vertices)
        if (std::fabs(v.px - 44.0f) < 1e-3f && std::fabs(v.pz) < 1e-3f) at_44 = v.u1 < -0.5f ? v.v1 : 0.0f;
    std::printf("the weight 4 m inside the patch's border: %.4f\n", static_cast<double>(at_44));
    JAGE_CHECK(std::fabs(at_44 - 0.5f) < 1e-4f);
    // each tier's mesh, and what of it a 1200 m lake draws
    struct Count { wa::OceanTier tier; float radius; std::size_t vertices, indices; std::uint32_t drawn; };
    for (const Count& c : {Count{wa::OceanTier::High, 48, 22017, 131712, 117312}, Count{wa::OceanTier::Medium, 32, 12961, 77376, 67776}, Count{wa::OceanTier::Low, 16, 10625, 63360, 53760}}) {
        const d::LakePatchMesh made = d::lake_patch_mesh(wa::wake_shape(c.tier).patch);
        d::LakePatch p;
        JAGE_CHECK(d::lake_patch(t, lake, 0, 0, wa::wake_shape(c.tier).patch, p));
        const std::uint32_t drawn = d::lake_patch_indices(made.levels, p);
        std::printf("tier %d: a patch of %.0f m, %zu vertices and %zu indices, %u drawn on a 1200 m lake\n", static_cast<int>(c.tier), static_cast<double>(wa::wake_shape(c.tier).patch), made.mesh.vertices.size(), made.mesh.indices.size(), drawn);
        JAGE_CHECK(wa::wake_shape(c.tier).patch == c.radius && made.mesh.vertices.size() == c.vertices && made.mesh.indices.size() == c.indices && drawn == c.drawn);
    }
    d::LakePatch none;
    JAGE_CHECK(!d::lake_patch(t, lake, 0, 0, 0, none) && !d::lake_patch(t, lake, 700, 0, 48, none));
}

// Acceptance (R7): the colour pass draws the displaced surface, as the pre-pass does: from 0.25 m over the lake, looking level across the
// wake, the water the colour pass draws above the horizon (where the flat lake has none) is where the pre-pass sees water there
JAGE_TEST(wake, the_colour_pass_draws_the_displaced_surface) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-colour-pass");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    e::Entity cam{};
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) if (v.count > 0) cam = v.entities()[0];
    }
    rn::RenderSettings s = settings();
    s.width = 320;
    s.height = 180;
    std::size_t covered = 0, agree = 0, seen = 0;
    for (int k = 0; k < 4; ++k) {
        const double yaw = k * kPi / 2;
        w.get<Transform>(cam)->position = {0, 0.25f, 0};
        w.get<Transform>(cam)->rotation = {0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
        std::vector<std::uint8_t> flat, waked;
        wa::clear_wakes(w);
        JAGE_CHECK(r.render_to_image(w, s, flat, error) && r.render_to_image(w, s, flat, error));
        wa::submit_wake(w, passing(-6, 6));
        JAGE_CHECK(r.render_to_image(w, s, waked, error) && r.render_to_image(w, s, waked, error));
        std::vector<float> depth;
        std::uint32_t dw = 0, dh = 0;
        JAGE_CHECK(wa::read_front_depth(r, depth, dw, dh) && dw == s.width && dh == s.height && flat.size() == waked.size() && flat.size() == std::size_t{dw} * dh * 4);
        if (depth.size() < std::size_t{dw} * dh || flat.size() < std::size_t{dw} * dh * 4) continue;
        // the rows above the horizon, a pixel clear of it
        for (std::uint32_t y = 0; y + 2 < dh / 2; ++y)
            for (std::uint32_t x = 0; x < dw; ++x) {
                const std::size_t i = std::size_t{y} * dw + x;
                bool drawn = false;
                for (int ch = 0; ch < 3; ++ch) drawn = drawn || flat[i * 4 + static_cast<std::size_t>(ch)] != waked[i * 4 + static_cast<std::size_t>(ch)];
                const bool water = depth[i] < 1e29f;
                covered += water ? 1u : 0u;
                seen += drawn ? 1u : 0u;
                agree += drawn == water ? 1u : 0u;
            }
    }
    const std::size_t total = std::size_t{4} * (s.height / 2 - 2) * s.width;
    std::printf("above the horizon, four views level at 0.25 m: the pre-pass sees water in %zu pixels, the colour pass changed %zu, %zu of %zu agree\n", covered, seen, agree, total);
    JAGE_CHECK(covered > 50 && seen > 50 && total - agree <= covered / 4);
    wa::detach_renderer(r);
}

// Bug: the patch's weight ignored the lake's own sides, so with the camera near one the lake's outline rose and fell with the wake.
// Every outline vertex weighs 0 and a vertex 4 m inside a side weighs a half, at a side and at a corner
JAGE_TEST(wake, a_lakes_outline_takes_no_wake_height) {
    namespace d = jage::water::detail;
    wa::link_water_components();
    Transform t;
    t.position = {0, -1, 0};
    wa::Water lake;
    lake.size = {1200, 2, 1200};
    for (const auto& [x, z] : {std::pair{590.0, 0.0}, std::pair{590.0, -592.0}}) {
        const d::LakeMesh m = placed_lake(t, lake, x, z, 48);
        float outline_most = 0, inner = -1;
        std::size_t outline = 0;
        for (const jage::renderer::GpuVertex& v : m.vertices) {
            if (v.u1 > -0.5f) continue;
            if (std::fabs(std::fabs(v.px) - 600.0f) < 1e-3f || std::fabs(std::fabs(v.pz) - 600.0f) < 1e-3f) { outline_most = std::max(outline_most, v.v1); ++outline; }
            if (std::fabs(v.px - 596.0f) < 1e-3f && std::fabs(v.pz - static_cast<float>(z < 0 ? -596.0 : 0.0)) < 1e-3f) inner = v.v1;
        }
        std::printf("camera at (%.0f, %.0f): %zu patch vertices on the outline, the most weight %.4f; 4 m inside the side %.4f\n", x, z, outline, static_cast<double>(outline_most), static_cast<double>(inner));
        JAGE_CHECK(outline > 100 && outline_most == 0.0f && std::fabs(inner - 0.5f) < 1e-4f);
    }
}

// Bug: with the camera near the lake's side the outline moved by the wake's height, a step against a river beside it, which takes
// none. Looking down 60 m over the side, the pre-pass's surface on the two sides of the seam differs by no more than its slope gives
JAGE_TEST(wake, a_lake_beside_a_river_shows_no_step_at_its_side) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-seam");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    jage::spline::link_spline_components();
    const e::Entity river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    jage::spline::Spline& sp = *w.get<jage::spline::Spline>(river);
    sp.points.clear();
    for (const jage::schema::Vec3 p : {jage::schema::Vec3{620, 0, -300}, jage::schema::Vec3{620, 0, 300}}) sp.points.push_back(p);
    jage::spline::SplineSweep& sweep = *w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-20, 0});
    sweep.profile.push_back(jage::schema::Vec2{20, 0});
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    e::Entity cam{};
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) if (v.count > 0) cam = v.entities()[0];
    }
    const double cx = 598;
    w.get<Transform>(cam)->position = {static_cast<float>(cx), 60, 0};
    // a 40 m vessel at 5 m/s along the lake's side, 8 m inside it
    wa::submit_wake(w, wa::steady_wake(592, 10, 0, 5, 0, 30, 100, 40, 8, 0.6f, 0.6f));
    rn::RenderSettings s = settings();
    s.width = 640;
    s.height = 360;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(r.render_to_image(w, s, px, error) && r.render_to_image(w, s, px, error));
    wa::WakeLevelRead h;
    std::vector<float> depth;
    std::uint32_t dw = 0, dh = 0;
    JAGE_CHECK(wa::render_stats(r).wake_patches == 1 && wa::read_wake(r, 2, h) && wa::read_front_depth(r, depth, dw, dh) && dw == s.width && dh == s.height);
    if (h.rgba.empty() || depth.size() < std::size_t{dw} * dh) { wa::detach_renderer(r); jage::spline::release(w); return; }
    // per row within 30 m of the camera the last pixel on the lake and the first on the river: their heights
    const double tn = std::tan(30.0 * kPi / 180.0);
    double step = 0, field = 0;
    std::uint32_t rows = 0;
    for (std::uint32_t y = 0; y < dh; ++y) {
        double lake_h = 0, river_h = 0;
        bool have_lake = false, have_river = false;
        for (std::uint32_t x = 0; x < dw; ++x) {
            const double dd = static_cast<double>(depth[std::size_t{y} * dw + x]);
            if (!(dd < 1e29)) continue;
            const double wx = cx + (x + 0.5 - dw / 2.0) / (dh / 2.0) * tn * dd, wz = (y + 0.5 - dh / 2.0) / (dh / 2.0) * tn * dd;
            if (std::fabs(wz) > 30) continue;
            if (wx < 600) { lake_h = 60.0 - dd; have_lake = true; }
            else if (!have_river) { river_h = 60.0 - dd; have_river = true; field = std::max(field, std::fabs(level_height(h, 600, wz))); }
        }
        if (!have_lake || !have_river) continue;
        step = std::max(step, std::fabs(lake_h - river_h));
        ++rows;
    }
    std::printf("%u rows across the seam: the largest step %.4f m, the wake's height at the seam up to %.4f m\n", rows, step, field);
    JAGE_CHECK(rows > 200 && field > 0.1 && step < 0.03);
    wa::detach_renderer(r);
    jage::spline::release(w);
}

// Bug: a camera that crossed a 4 m step built and uploaded a lake mesh on the window's thread, 1.8 to 3.2 ms. Over 100 m beside a
// vessel, and back after the wake has gone and come again, one mesh is made
JAGE_TEST(wake, a_moving_camera_builds_no_lake_mesh) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-patch-meshes");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    e::Entity cam{};
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) if (v.count > 0) cam = v.entities()[0];
    }
    wa::submit_wake(w, passing(10, 6));
    std::vector<std::uint8_t> px;
    std::uint32_t drawn = 0, steps = 0;
    const auto at = [&](float x) {
        w.get<Transform>(cam)->position = {x, 60, 0};
        JAGE_CHECK(r.render_to_image(w, settings(), px, error));
        const wa::RenderStats st = wa::render_stats(r);
        drawn += st.wake_patches;
        ++steps;
        return st.wake_patch_builds;
    };
    std::uint32_t builds = 0;
    for (int k = 0; k <= 25; ++k) builds = at(static_cast<float>(4 * k));
    wa::clear_wakes(w);
    const std::uint32_t before = drawn, moved = steps;
    for (int f = 0; f < 183; ++f) (void)at(100);
    const std::uint32_t idle = drawn - before;
    wa::submit_wake(w, passing(10, 6));
    const std::uint32_t again = at(0);
    std::printf("a camera over 100 m in %u steps: %u patches drawn, %u meshes made; without a wake %u drawn; with one again %u made\n", moved, before, builds, idle, again);
    JAGE_CHECK(before == moved && builds == 1 && idle == 0 && again == 1);
    wa::detach_renderer(r);
}

// Bug: the barycentric wireframe, the only one without hardware line fill, drew a lake's patch where its mesh lies about the origin and past
// the lake's sides. A lake of 40 m turned by 30 degrees, a patch about a camera beside its middle: every line lies on the lake
JAGE_TEST(wake, the_barycentric_wireframe_draws_a_lakes_patch_on_the_lake) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-patch-lines");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    const e::Entity lake = lake_world(w);
    constexpr float kTurn = 0.52359878f;
    w.get<wa::Water>(lake)->size = {40, 2, 40};
    w.get<Transform>(lake)->position = {8, -1, 0};
    w.get<Transform>(lake)->rotation = {0, std::sin(kTurn / 2), 0, std::cos(kTurn / 2)};
    wa::submit_wake(w, passing(10, 6));
    std::size_t on[2] = {}, off[2] = {};
    for (int k = 0; k < 2; ++k) {
        rn::RenderSettings s = settings();
        s.width = s.height = 256;
        s.debug_view = rn::kWireframeDebugView;
        s.wireframe_barycentric = k == 1;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(r.render_to_image(w, s, px, error) && px.size() == 256 * 256 * 4 && wa::render_stats(r).wake_patches == 1);
        if (px.size() != 256 * 256 * 4) return;
        const double metres = 2 * 60 * std::tan(30 * 3.14159265358979 / 180) / 256;
        for (int y = 0; y < 256; ++y)
            for (int x = 0; x < 256; ++x) {
                if (px[(static_cast<std::size_t>(y) * 256 + static_cast<std::size_t>(x)) * 4 + 1] < 100) continue;
                const double wx = (x + 0.5 - 128) * metres - 8, wz = (y + 0.5 - 128) * metres, c = std::cos(static_cast<double>(kTurn)), t = std::sin(static_cast<double>(kTurn));
                const bool inside = std::max(std::fabs(wx * c - wz * t), std::fabs(wx * t + wz * c)) < 20 + 1.5 * metres;
                ++(inside ? on : off)[k];
            }
    }
    std::printf("    lines on the lake and beside it: hardware fill %zu and %zu, barycentric %zu and %zu\n", on[0], off[0], on[1], off[1]);
    JAGE_CHECK(on[1] > 500 && off[1] == 0 && off[0] == 0);
    wa::detach_renderer(r);
}

// Bug: the patch was built from any camera height, 0.5 m cells far below a pixel 1300 m up. Above four radii over the lake no patch
JAGE_TEST(wake, a_high_camera_builds_no_patch) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-wake-high-camera");
    if (!dev) return;
    rn::Renderer r(*dev);
    std::string error;
    JAGE_CHECK(r.init(error));
    wa::attach_renderer(r);
    e::World w;
    lake_world(w);
    e::Entity cam{};
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) if (v.count > 0) cam = v.entities()[0];
    }
    wa::submit_wake(w, passing(-6, 6));
    std::vector<std::uint8_t> px;
    const auto at = [&](float y, rn::WaterWeatherTier tier) {
        w.get<Transform>(cam)->position = {0, y, 0};
        JAGE_CHECK(r.render_to_image(w, settings(tier), px, error));
        return wa::render_stats(r).wake_patches;
    };
    const std::uint32_t high_1300 = at(1300, rn::WaterWeatherTier::High), high_193 = at(193, rn::WaterWeatherTier::High), high_191 = at(191, rn::WaterWeatherTier::High);
    const std::uint32_t low_65 = at(65, rn::WaterWeatherTier::Low), low_63 = at(63, rn::WaterWeatherTier::Low);
    const std::uint32_t builds = wa::render_stats(r).wake_patch_builds;
    std::printf("lake patches: High at 1300 m %u, 193 m %u, 191 m %u; Low at 65 m %u, 63 m %u; %u built\n", high_1300, high_193, high_191, low_65, low_63, builds);
    JAGE_CHECK(high_1300 == 0 && high_193 == 0 && high_191 == 1 && low_65 == 0 && low_63 == 1 && builds == 2);
    wa::detach_renderer(r);
}
