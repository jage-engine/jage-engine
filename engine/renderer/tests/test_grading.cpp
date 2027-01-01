// The grading strip and the uber pass against a CPU evaluation of manual 15, "Grading strip".
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "../src/shader_internal.hpp"

namespace rn = jage::renderer;

namespace jage::renderer {
struct GradingTest {
    static std::size_t kept(const Renderer& renderer) { return renderer.grading_strips_.size(); }
    static void use_transients(Renderer& renderer) { renderer.grading_keep_frames_ = 0; }

    static bool replace_program(Renderer& renderer, std::string& error) {
        auto fresh = make_post_program(renderer.device_, "post_lut.slang", "fsMain", rhi::Format::RGBA16Float, 1, Renderer::Blend::None, error);
        if (!fresh || !fresh->pipeline().valid()) return false;
        auto& old = renderer.post_programs_["lut"];
        old->stages.reset();
        old->lazy.release();
        old = std::move(fresh);
        return true;
    }
};
}  // namespace jage::renderer

JAGE_TEST(grading, each_view_reuses_only_its_last_complete_grading_strip) {
    struct GradingDevice final : jage::rhi::testing::ForwardingDevice {
        GradingDevice(std::unique_ptr<jage::rhi::Device> inner, jage::rhi::Capabilities caps)
            : ForwardingDevice(std::move(inner), "grading"), native(std::move(caps)) {}
        const jage::rhi::Capabilities& capabilities() const noexcept override { return native; }
        std::string lost_reason() const override { return lost ? "lost by the test" : ForwardingDevice::lost_reason(); }
        std::uint64_t refused_submits() const noexcept override { return ForwardingDevice::refused_submits() + refused; }
        jage::rhi::Capabilities native;
        bool lost = false;
        std::uint64_t refused = 0;
    };
    auto device = jage::test::try_create_native_device("grading-tests", true);
    if (!jage::test::require_graphics_device(device, "colour grading")) return;
    const jage::jobs::ScopedStart pool;
    const auto caps = device->capabilities();
    GradingDevice dev(std::move(device), caps);
    rn::Renderer renderer(dev);
    std::string error;
    const bool ready = renderer.init(error);
    JAGE_CHECK(ready);
    if (!ready) return;
    jage::ecs::World world;
    rn::TestScene scene;
    const bool built = rn::build_test_scene(renderer, world, scene, error);
    JAGE_CHECK(built);
    if (!built) return;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.width = 96;
    settings.height = 54;
    rn::ExtractedCamera first{*world.get<rn::Camera>(scene.camera), rn::Mat4::translation(0, 2.2f, 6.5f), true, scene.camera.id()};
    first.camera.post_processing = true;
    const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    rn::ExtractedCamera second = first;
    second.entity = world.create(ct).id();
    second.world = rn::Mat4::translation(16, 2.2f, 6.5f);
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const auto global = world.create(vt), local = world.create(vt);
    world.get<rn::Volume>(global)->profile.id = 1;
    world.get<rn::Volume>(local)->profile.id = 2;
    world.get<rn::Volume>(local)->global = false;
    world.get<rn::Volume>(local)->priority = 1;
    world.get<jage::scene::Transform>(local)->position = {0, 2.2f, 6.5f};
    rn::VolumeProfile base, grade;
    base.settings.color_adjustments.contrast = {-30, true};
    renderer.volumes().bind_profile(1, base);
    grade.settings.color_adjustments.contrast = {10, true};
    const auto bind = [&](float weight) {
        renderer.volumes().bind_profile(2, grade);
        world.get<rn::Volume>(local)->weight = weight;
        world.advance_tick();
    };
    const auto builds = [&] {
        const auto names = renderer.post_pass_names();
        return std::count(names.begin(), names.end(), "grading-lut");
    };
    using Image = std::vector<std::uint8_t>;
    Image image;
    const auto draw = [&](const rn::ExtractedCamera& view, int expected) {
        settings.view = &view;
        JAGE_CHECK(renderer.render_to_image(world, settings, image, error));
        JAGE_CHECK(builds() == expected);
    };
    bind(1);
    draw(first, 1);
    const Image still = image;
    for (int i = 1; i < 60; ++i) draw(first, 0);
    JAGE_CHECK(!still.empty() && image == still);
    grade.settings.color_adjustments.contrast.value = 50;
    bind(1);
    draw(first, 1);
    const Image changed = image;
    draw(first, 0);
    JAGE_CHECK(image == changed && changed != still);
    std::array<Image, 4> blend;
    for (std::size_t i = 0; i < blend.size(); ++i) {
        bind(0.8f - 0.2f * static_cast<float>(i));
        draw(first, 1);
        blend[i] = image;
        JAGE_CHECK(image != (i == 0 ? changed : blend[i - 1]));
    }
    bind(1);
    draw(first, 1);
    JAGE_CHECK(renderer.stats().volumes.applied == 2 && image == changed);
    draw(second, 1);
    JAGE_CHECK(renderer.stats().volumes.applied == 1);
    const Image other = image;
    for (int i = 0; i < 3; ++i) {
        draw(first, 0);
        JAGE_CHECK(image == changed);
        draw(second, 0);
        JAGE_CHECK(image == other);
    }
    grade.settings.color_adjustments.post_exposure = {1, true};
    bind(1);
    draw(first, 0);
    grade.settings.color_curves.master = {{{0, 0, 0, 1}, {1, 1, 1, 0}}, true};
    bind(1);
    draw(first, 1);
    grade.settings.color_curves.master.keys[0].out_tangent = 0.25f;
    bind(1);
    draw(first, 1);
    draw(first, 0);
    grade.settings.color_curves.master.override = false;
    bind(1);
    draw(first, 1);
    settings.grading_hdr = false;
    draw(first, 1);
    settings.lut_size = 65;
    draw(first, 1);
    settings.lut_size = 66;
    draw(first, 0);
    JAGE_CHECK(rn::GradingTest::kept(renderer) == 2);
    draw(first, 0);
    JAGE_CHECK(rn::GradingTest::kept(renderer) == 1);
    JAGE_CHECK(rn::GradingTest::replace_program(renderer, error));
    draw(first, 1);
    draw(first, 0);
    ++dev.refused;
    draw(first, 1);
    draw(first, 0);
    dev.lost = true;
    settings.post = false;
    draw(first, 0);
    JAGE_CHECK(rn::GradingTest::kept(renderer) == 0);
    dev.lost = false;
    settings.post = true;
    draw(first, 1);
    draw(first, 0);
    settings.grading_hdr = true;
    settings.lut_size = 32;
    draw(first, 1);
    grade.settings.tonemapping.mode = {rn::TonemappingMode::Filmic, true};
    bind(1);
    draw(first, 1);
    grade.settings.tonemapping.exposure_bias = {1.5f, true};
    bind(1);
    draw(first, 1);
    draw(first, 0);

    // Drop a graph after declaration. Its unrecorded strip must miss even with the same pipeline.
    settings.lut_size = 16;
    dev.begin_frame();
    {
        jage::rendergraph::Graph graph(dev);
        graph.begin();
        jage::rhi::TextureDesc td;
        td.width = settings.width;
        td.height = settings.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled;
        renderer.render(world, graph, graph.create_texture(td), settings);
        JAGE_CHECK(builds() == 1);
    }
    dev.end_frame();
    draw(first, 1);
    draw(first, 0);
    settings.post = false;
    for (int i = 0; i < 9; ++i) draw(first, 0);
    JAGE_CHECK(rn::GradingTest::kept(renderer) == 0);
    settings.post = true;
    draw(first, 1);

    // Replay the same values through the original transient render target.
    rn::GradingTest::use_transients(renderer);
    settings.lut_size = 32;
    grade = rn::VolumeProfile{};
    grade.settings.color_adjustments.contrast = {10, true};
    bind(1);
    draw(first, 1);
    JAGE_CHECK(image == still);
    grade.settings.color_adjustments.contrast.value = 50;
    bind(1);
    draw(first, 1);
    JAGE_CHECK(image == changed);
    for (std::size_t i = 0; i < blend.size(); ++i) {
        bind(0.8f - 0.2f * static_cast<float>(i));
        draw(first, 1);
        JAGE_CHECK(image == blend[i]);
    }
}

namespace {
using C3 = std::array<double, 3>;
using M3 = std::array<C3, 3>;

constexpr double kPi = 3.14159265358979323846;

C3 operator+(C3 a, C3 b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
C3 operator-(C3 a, C3 b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
C3 operator*(C3 a, C3 b) { return {a[0] * b[0], a[1] * b[1], a[2] * b[2]}; }
C3 operator*(C3 a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }
C3 splat(double v) { return {v, v, v}; }
template <typename F> C3 each(C3 a, F f) { return {f(a[0]), f(a[1]), f(a[2])}; }
double dot(C3 a, C3 b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
double top(C3 a) { return std::max({a[0], a[1], a[2]}); }
double bottom(C3 a) { return std::min({a[0], a[1], a[2]}); }
double f64(float v) { return static_cast<double>(v); }
double clamp01(double v) { return std::clamp(v, 0.0, 1.0); }
C3 mix(C3 a, C3 b, double t) { return a + (b - a) * t; }

C3 mul3(const M3& m, C3 v) { return {dot(m[0], v), dot(m[1], v), dot(m[2], v)}; }
M3 product(const M3& a, const M3& b) {
    M3 r{};
    for (std::size_t i = 0; i < 3; ++i) for (std::size_t j = 0; j < 3; ++j) for (std::size_t k = 0; k < 3; ++k) r[i][j] += a[i][k] * b[k][j];
    return r;
}
M3 inverse(const M3& m) {
    const double det = dot(m[0], {m[1][1] * m[2][2] - m[1][2] * m[2][1], m[1][2] * m[2][0] - m[1][0] * m[2][2], m[1][0] * m[2][1] - m[1][1] * m[2][0]});
    M3 r{};
    for (std::size_t i = 0; i < 3; ++i) for (std::size_t j = 0; j < 3; ++j) {
        const std::size_t a = (j + 1) % 3, b = (j + 2) % 3, c = (i + 1) % 3, d = (i + 2) % 3;
        r[i][j] = (m[a][c] * m[b][d] - m[a][d] * m[b][c]) / det;
    }
    return r;
}
C3 xy_white(double x, double y) { return {x / y, 1.0, (1.0 - x - y) / y}; }
// RGB to XYZ from chromaticities, white at Y = 1
M3 primaries_to_xyz(const std::array<std::array<double, 2>, 3>& p, std::array<double, 2> w) {
    M3 cols{};
    for (std::size_t i = 0; i < 3; ++i) { const C3 c = xy_white(p[i][0], p[i][1]); for (std::size_t r = 0; r < 3; ++r) cols[r][i] = c[r]; }
    const C3 s = mul3(inverse(cols), xy_white(w[0], w[1]));
    for (std::size_t r = 0; r < 3; ++r) for (std::size_t i = 0; i < 3; ++i) cols[r][i] *= s[i];
    return cols;
}
M3 bradford(std::array<double, 2> from, std::array<double, 2> to) {
    const M3 cone = {{{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}}};
    const C3 gain = mul3(cone, xy_white(to[0], to[1]));
    const C3 src = mul3(cone, xy_white(from[0], from[1]));
    M3 scale{};
    for (std::size_t i = 0; i < 3; ++i) scale[i][i] = gain[i] / src[i];
    return product(inverse(cone), product(scale, cone));
}

struct Spaces {
    M3 ap0_xyz, ap1_xyz, rec709_xyz;
    M3 rec709_ap0, ap0_ap1, ap1_ap0, xyz_ap1, xyz_rec709, d60_d65;
    Spaces() {
        const std::array<double, 2> aces_white = {0.32168, 0.33767}, d65 = {0.3127, 0.3290};
        ap0_xyz = primaries_to_xyz({{{0.7347, 0.2653}, {0.0, 1.0}, {0.0001, -0.0770}}}, aces_white);
        ap1_xyz = primaries_to_xyz({{{0.713, 0.293}, {0.165, 0.830}, {0.128, 0.044}}}, aces_white);
        rec709_xyz = primaries_to_xyz({{{0.64, 0.33}, {0.30, 0.60}, {0.15, 0.06}}}, d65);
        rec709_ap0 = product(inverse(ap0_xyz), product(bradford(d65, aces_white), rec709_xyz));
        ap0_ap1 = product(inverse(ap1_xyz), ap0_xyz);
        ap1_ap0 = inverse(ap0_ap1);
        xyz_ap1 = inverse(ap1_xyz);
        xyz_rec709 = inverse(rec709_xyz);
        d60_d65 = bradford(aces_white, d65);
    }
};
const Spaces& spaces() { static const Spaces s; return s; }

double decode_srgb(double c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
double encode_srgb(double c) { return c <= 0.0031308 ? 12.92 * c : 1.055 * std::pow(std::max(c, 0.0), 1.0 / 2.4) - 0.055; }
double rec709_y(C3 c) { return dot({0.2126729, 0.7151522, 0.0721750}, c); }
double ap1_y(C3 c) { return dot(spaces().ap1_xyz[1], c); }
double to_logc(double x) { return 0.244161 * std::log10(5.555556 * x + 0.047996) + 0.386036; }
double from_logc(double y) { return (std::pow(10.0, (y - 0.386036) / 0.244161) - 0.047996) / 5.555556; }

// Hexcone HSV, grey assigned zero hue and saturation.
C3 hsv_of(C3 c) {
    const double v = top(c), chroma = v - bottom(c), k = 6 * chroma;
    if (chroma == 0) return {0, 0, v};
    double h;
    if (c[0] >= std::max(c[1], c[2])) h = std::fmod((c[1] - c[2]) / k + 1.0, 1.0);
    else if (c[1] >= c[2]) h = 1.0 / 3.0 + (c[2] - c[0]) / k;
    else h = 2.0 / 3.0 + (c[0] - c[1]) / k;
    return {h, chroma / v, v};
}
C3 rgb_of(C3 hsv) {
    C3 out{};
    const double offsets[3] = {0.0, 2.0 / 3.0, 1.0 / 3.0};
    for (std::size_t i = 0; i < 3; ++i) {
        const double f = hsv[0] + offsets[i];
        const double w = clamp01(std::fabs((f - std::floor(f)) * 6 - 3) - 1);
        out[i] = hsv[2] * (1 + (w - 1) * hsv[1]);
    }
    return out;
}
double soft_light(double a, double b) { return b < 0.5 ? 2 * a * b + a * a * (1 - 2 * b) : std::sqrt(a) * (2 * b - 1) + 2 * a * (1 - b); }

// The ACEScc curve per component
double cc_encode(double x) {
    x = std::max(x, 0.0);
    return ((x < std::exp2(-15.0) ? std::log2(std::exp2(-16.0) + 0.5 * x) : std::log2(x)) + 9.72) / 17.52;
}
double cc_decode(double y) {
    if (y < (9.72 - 15) / 17.52) return 2 * (std::exp2(y * 17.52 - 9.72) - std::exp2(-16.0));
    return y < (std::log2(65504.0) + 9.72) / 17.52 ? std::exp2(y * 17.52 - 9.72) : 65504.0;
}
double smooth01(double e0, double e1, double x) { const double t = clamp01((x - e0) / (e1 - e0)); return t * t * (3 - 2 * t); }

// The fitted ACES tonemapper, ACES in, linear Rec.709 out
C3 aces_display(C3 aces) {
    const Spaces& s = spaces();
    const double hi = top(aces), lo = bottom(aces);
    const double sat = (std::max(hi, 1e-10) - std::max(lo, 1e-10)) / std::max(hi, 1e-2);
    const double r = aces[0], g = aces[1], b = aces[2];
    const double yc = (r + g + b + 1.75 * std::sqrt(std::max(b * (b - g) + g * (g - r) + r * (r - b), 0.0))) / 3;
    const double sx = (sat - 0.4) / 0.2, t = std::max(1 - std::fabs(sx / 2), 0.0);
    const double sig = (1 + (sx > 0 ? 1 : (sx < 0 ? -1 : 0)) * (1 - t * t)) / 2;
    const double gain = 0.05 * sig;
    const double glow = yc <= 0.08 * 2 / 3 ? gain : (yc >= 0.16 ? 0.0 : gain * (0.08 / yc - 0.5));
    aces = aces * (1 + glow);
    double hue = 0;
    if (!(aces[0] == aces[1] && aces[1] == aces[2])) {
        hue = std::atan2(std::sqrt(3.0) * (aces[1] - aces[2]), 2 * aces[0] - aces[1] - aces[2]) * 180 / kPi;
        if (hue < 0) hue += 360;
    }
    if (hue > 180) hue -= 360;
    const double band = smooth01(0, 1, 1 - std::fabs(2 * hue / 135));
    aces[0] += band * band * sat * (0.03 - aces[0]) * (1 - 0.82);
    C3 ap1 = each(mul3(s.ap0_ap1, aces), [](double v) { return std::max(v, 0.0); });
    ap1 = mix(splat(ap1_y(ap1)), ap1, 0.96);
    C3 cv = each(ap1, [](double x) { return (x * (x + 0.0245786) - 0.000090537) / (x * (0.983729 * x + 0.4329510) + 0.238081); });
    C3 xyz = mul3(s.ap1_xyz, cv);
    const double sum = std::max(xyz[0] + xyz[1] + xyz[2], 1e-10);
    const double x = xyz[0] / sum, y = xyz[1] / sum, big_y = std::pow(std::max(xyz[1], 0.0), 0.9811);
    const double k = big_y / std::max(y, 1e-10);
    cv = mul3(s.xyz_ap1, {x * k, big_y, (1 - x - y) * k});
    cv = mix(splat(ap1_y(cv)), cv, 0.93);
    return mul3(s.xyz_rec709, mul3(s.d60_d65, mul3(s.ap1_xyz, cv)));
}
// manual 15, "Tonemapping": Khronos PBR Neutral and Hable's Filmic
C3 neutral_display(C3 c) {
    c = each(c, [](double v) { return std::max(v, 0.0); });
    const double x = bottom(c);
    c = c - splat(x < 0.08 ? x - 6.25 * x * x : 0.04);
    const double peak = top(c);
    if (peak < 0.76) return c;
    const double d = 0.24, np = 1 - d * d / (peak + d - 0.76);
    c = c * (np / peak);
    return mix(c, splat(np), 1 - 1 / (0.15 * (peak - np) + 1));
}
C3 filmic_display(C3 c, const rn::Tonemapping& t) {
    const double a = f64(t.shoulder_strength.value), b = f64(t.linear_strength.value), cc = f64(t.linear_angle.value), d = f64(t.toe_strength.value), e = f64(t.toe_numerator.value), f = f64(t.toe_denominator.value);
    const auto curve = [&](double x) { return (x * (a * x + cc * b) + d * e) / (x * (a * x + b) + d * f) - e / f; };
    const double white = curve(f64(t.white_point.value));
    return each(c, [&](double x) { return curve(std::max(0.0, x) * f64(t.exposure_bias.value)) / white; });
}

// Evaluate one segment as a cubic Bezier with the key derivatives fixing its inner controls.
double curve_sample(const rn::Curve& c, int which, double t) {
    if (c.keys.empty()) return which < 4 ? t : 0.5;
    const auto& first = c.keys.front();
    const auto& last = c.keys.back();
    if (c.keys.size() == 1) return f64(first.value);
    if (which == 4 || which == 5) {
        t -= std::floor(t);
        if (t < f64(first.time) || t > f64(last.time)) {
            if (t < f64(first.time)) t += 1;
            return std::lerp(f64(last.value), f64(first.value), smooth01(f64(last.time), 1 + f64(first.time), t));
        }
    }
    if (t <= f64(first.time)) return f64(first.value);
    if (t >= f64(last.time)) return f64(last.value);
    std::size_t k = 1;
    while (f64(c.keys[k].time) < t) ++k;
    const auto& a = c.keys[k - 1];
    const auto& b = c.keys[k];
    const double dt = f64(b.time) - f64(a.time), u = (t - f64(a.time)) / dt, v = 1 - u;
    const double p = f64(a.value) + dt * f64(a.out_tangent) / 3;
    const double q = f64(b.value) - dt * f64(b.in_tangent) / 3;
    return v * v * v * f64(a.value) + 3 * v * u * (v * p + u * q) + u * u * u * f64(b.value);
}

C3 aces_contrast(C3 linear_srgb, double slope) {
    const C3 ap1 = mul3(spaces().ap0_ap1, mul3(spaces().rec709_ap0, linear_srgb));
    const double mid = cc_encode(0.18);
    return each(ap1, [&](double v) { return cc_decode(mid + slope * (cc_encode(v) - mid)); });
}

struct Grading {
    rn::PostSettings ps;
    bool hdr = false;
    std::array<std::array<double, 128>, 8> curves{};
    M3 balance{};
    C3 lift{}, gamma{}, gain{}, shadows{}, midtones{}, highlights{};

    Grading(const rn::PostSettings& settings, bool hdr_mode) : ps(settings), hdr(hdr_mode) {
        const std::array<const rn::Curve*, 8> c = {&ps.color_curves.master, &ps.color_curves.red, &ps.color_curves.green, &ps.color_curves.blue, &ps.color_curves.hue_vs_hue, &ps.color_curves.hue_vs_sat, &ps.color_curves.sat_vs_sat, &ps.color_curves.lum_vs_sat};
        for (std::size_t i = 0; i < c.size(); ++i)
            for (std::size_t j = 0; j < curves[i].size(); ++j)
                curves[i][j] = curve_sample(*c[i], static_cast<int>(i), static_cast<double>(j) / 127);
        const auto white = [](double temperature, double tint) {
            const double x = 0.3127 - std::clamp(temperature, -100.0, 100.0) / 1600;
            const double y = -3 * x * x + 2.87 * x - 0.275;
            const double angle = std::atan(2.87 - 6 * x);
            const double travel = std::clamp(tint, -100.0, 100.0) / 1600;
            return xy_white(x - std::sin(angle) * travel, y + std::cos(angle) * travel);
        };
        const M3 cat02 = {{{0.7328, 0.4296, -0.1624}, {-0.7036, 1.6975, 0.0061}, {0.0030, 0.0136, 0.9834}}};
        const C3 src = mul3(cat02, white(f64(ps.white_balance.temperature.value), f64(ps.white_balance.tint.value)));
        const C3 dst = mul3(cat02, white(0, 0));
        M3 scale{};
        for (std::size_t i = 0; i < 3; ++i) scale[i][i] = dst[i] / src[i];
        const M3 cones = product(cat02, spaces().rec709_xyz);
        balance = product(inverse(cones), product(scale, cones));
        const auto wheel = [](const jage::schema::Vec4& v) {
            C3 stops{f64(v.x), f64(v.y), f64(v.z)};
            const double offset = f64(v.w) - (stops[0] + stops[1] + stops[2]) / 3;
            return each(stops, [&](double value) { return std::clamp(value + offset, -1.0, 1.0); });
        };
        const auto twice = [](double stops) { return std::pow(2.0, stops); };
        lift = wheel(ps.lift_gamma_gain.lift.value) * 0.18;
        gamma = each(wheel(ps.lift_gamma_gain.gamma.value) * -1, twice);
        gain = each(wheel(ps.lift_gamma_gain.gain.value), twice);
        shadows = each(wheel(ps.shadows_midtones_highlights.shadows.value), twice);
        midtones = each(wheel(ps.shadows_midtones_highlights.midtones.value), twice);
        highlights = each(wheel(ps.shadows_midtones_highlights.highlights.value), twice);
    }

    double curve(std::size_t which, double t) const {
        const auto& samples = curves[which];
        const double x = clamp01(t) * 127;
        const auto left = static_cast<std::size_t>(x);
        return clamp01(std::lerp(samples[left], samples[std::min(left + 1, samples.size() - 1)], x - std::floor(x)));
    }

    C3 grade(C3 c) const {
        const Spaces& s = spaces();
        const bool aces = hdr && ps.tonemapping.mode.value == rn::TonemappingMode::ACES;
        const auto lum = [&](C3 v) { return aces ? ap1_y(v) : rec709_y(v); };
        const auto positive = [](double v) { return std::max(v, 0.0); };
        const jage::schema::Color& f = ps.color_adjustments.color_filter.value;
        c = mul3(balance, c) * C3{decode_srgb(f64(f.r)), decode_srgb(f64(f.g)), decode_srgb(f64(f.b))};
        c = c * gain + lift;
        for (std::size_t i = 0; i < 3; ++i) if (c[i] >= 0) c[i] = std::pow(c[i], gamma[i]);
        const rn::ChannelMixer& m = ps.channel_mixer;
        c = {dot(c, C3{f64(m.red_out_red.value), f64(m.red_out_green.value), f64(m.red_out_blue.value)}) / 100,
             dot(c, C3{f64(m.green_out_red.value), f64(m.green_out_green.value), f64(m.green_out_blue.value)}) / 100,
             dot(c, C3{f64(m.blue_out_red.value), f64(m.blue_out_green.value), f64(m.blue_out_blue.value)}) / 100};
        const double slope = f64(ps.color_adjustments.contrast.value) / 100 + 1;
        if (aces) c = aces_contrast(c, slope);
        else c = each(c, [&](double v) { return from_logc(std::lerp(to_logc(0.18), to_logc(positive(v)), slope)); });
        c = each(c, positive);
        const rn::ShadowsMidtonesHighlights& smh = ps.shadows_midtones_highlights;
        const auto weight = [y = lum(c)](double a, double b) {
            const double lo = std::min(a, b);
            return smooth01(lo, std::max({a, b, lo + 1.0 / 127}), y);
        };
        const double ws = 1 - weight(f64(smh.shadows_start.value), f64(smh.shadows_end.value));
        const double wh = weight(f64(smh.highlights_start.value), f64(smh.highlights_end.value));
        const double wm = positive(1 - ws - wh);
        c = c * (shadows * ws + midtones * wm + highlights * wh) * (1 / (ws + wm + wh));
        C3 hsv = hsv_of(c);
        const double boost = 2 * curve(5, hsv[0]) * 2 * curve(6, hsv[1]) * 2 * curve(7, lum(c));
        const double hue = hsv[0] + f64(ps.color_adjustments.hue_shift.value) / 360 + curve(4, hsv[0]) - 0.5;
        hsv[0] = hue - std::floor(hue);
        c = rgb_of(hsv);
        c = each(mix(splat(lum(c)), c, (1 + f64(ps.color_adjustments.saturation.value) / 100) * boost), positive);
        const double y = lum(c), scale = hdr ? 1 + top(c) : 1;
        const double bias = std::clamp(f64(ps.split_toning.balance.value) / 100, -1.0, 1.0);
        const double w = (1 - std::fabs(bias)) * y / (y + 0.18) + positive(bias);
        const auto& sh = ps.split_toning.shadows.value;
        const auto& hl = ps.split_toning.highlights.value;
        const C3 tint = mix({f64(sh.r), f64(sh.g), f64(sh.b)}, {f64(hl.r), f64(hl.g), f64(hl.b)}, w);
        for (std::size_t i = 0; i < 3; ++i) {
            const double split = soft_light(clamp01(c[i] / scale), clamp01(tint[i]));
            c[i] = scale * curve(i + 1, curve(0, split));
        }
        if (!hdr) return c;
        switch (ps.tonemapping.mode.value) {
            case rn::TonemappingMode::Filmic: return filmic_display(c, ps.tonemapping);
            case rn::TonemappingMode::ACES: return aces_display(mul3(s.ap1_ap0, c));
            case rn::TonemappingMode::Neutral: return each(c, to_logc);
            default: return each(c, [](double v) { return std::min(v, 65504.0); });
        }
    }
};

// Trilinear lookup from two bilinear taps in neighbouring blue slices.
struct Grid {
    std::uint32_t n = 0;
    std::vector<C3> at;
    C3 position(C3 c) const { return each(c, clamp01) * static_cast<double>(n - 1); }
    // p in texel coordinates, clamped to the strip
    C3 read_at(C3 p) const {
        const double s = static_cast<double>(n - 1);
        std::array<std::uint32_t, 3> i0{};
        C3 f{};
        for (std::size_t k = 0; k < 3; ++k) {
            const double x = std::clamp(p[k], 0.0, s), fl = std::min(std::floor(x), s);
            i0[k] = static_cast<std::uint32_t>(fl);
            f[k] = x - fl;
        }
        const auto texel = [&](std::uint32_t r, std::uint32_t g, std::uint32_t b) { return at[(std::min(b, n - 1) * n + std::min(g, n - 1)) * n + std::min(r, n - 1)]; };
        const auto plane = [&](std::uint32_t b) { return mix(mix(texel(i0[0], i0[1], b), texel(i0[0] + 1, i0[1], b), f[0]), mix(texel(i0[0], i0[1] + 1, b), texel(i0[0] + 1, i0[1] + 1, b), f[0]), f[1]); };
        return mix(plane(i0[2]), plane(i0[2] + 1), f[2]);
    }
    C3 read(C3 c) const { return read_at(position(c)); }
};
Grid grading_grid(const Grading& g, std::uint32_t n) {
    Grid grid;
    grid.n = n;
    grid.at.resize(static_cast<std::size_t>(n) * n * n);
    const double s = static_cast<double>(n - 1);
    for (std::uint32_t b = 0; b < n; ++b) for (std::uint32_t gi = 0; gi < n; ++gi) for (std::uint32_t r = 0; r < n; ++r) {
        C3 c = {r / s, gi / s, b / s};
        if (g.hdr) c = each(c, from_logc);
        grid.at[(b * n + gi) * n + r] = g.grade(c);
    }
    return grid;
}

// texels a bilinear weight may be off: D3D11 spec 7.18.5 snaps the position to 8 fractional bits, 3.2.4.1 allows 0.6 of a step
constexpr double kSamplerError = 0.6 / 256;
// llvmpipe's sampler, lavapipe's and GL's, rounds each lerp of an 8-bit texture to 8 bits (mesa-dev, 2019-04): two steps are 1/255, 1/36 of the user strip's 36/255 levels
constexpr double kLlvmpipeUnorm8Error = 1.0 / 36;

// The uber pass for one linear scene colour.
struct Lookup {
    const Grid* grading;
    const Grid* user;
    bool hdr, aces_ldr, user_on;
    double contribution;
    bool neutral = false;
    // how far light lies over the strip's end; Neutral takes it off as a whole and gets it back behind the strip (manual 15, "The most light a target holds")
    double over(const C3& colour) const { return hdr && neutral ? std::max(1.0, std::max({colour[0], colour[1], colour[2]}) / from_logc(1.0)) : 1.0; }
    // shift moves the in-plane positions of the user strip (0, 1) and the grading strip (2, 3) in texels
    C3 operator()(C3 colour, std::array<double, 4> shift) const {
        if (hdr) {
            const double beyond = over(colour);
            const C3 graded = grading->read_at(grading->position(each(colour * (1 / beyond), [](double v) { return clamp01(to_logc(v)); })) + C3{shift[2], shift[3], 0});
            return neutral ? neutral_display(each(graded, from_logc) * beyond) : graded;
        }
        if (aces_ldr) colour = aces_display(mul3(spaces().rec709_ap0, colour));
        colour = each(colour, clamp01);
        if (user_on) {
            const C3 s = each(colour, encode_srgb);
            colour = each(mix(s, user->read_at(user->position(s) + C3{shift[0], shift[1], 0}), contribution), decode_srgb);
        }
        return grading->read_at(grading->position(colour) + C3{shift[2], shift[3], 0});
    }
    // Neutral's LogC strip in RGBA16Float: half a step of its 11 significant bits on each texel, through the decode and the curve
    C3 storage_slack(C3 colour) const {
        if (!hdr || !neutral) return {};
        const double beyond = over(colour);
        const C3 graded = grading->read_at(grading->position(each(colour * (1 / beyond), [](double v) { return clamp01(to_logc(v)); })));
        const C3 centre = neutral_display(each(graded, from_logc) * beyond);
        C3 out{};
        for (std::size_t m = 0; m < 8; ++m) {
            C3 g = graded;
            for (std::size_t k = 0; k < 3; ++k) {
                int e = 0;
                (void)std::frexp(g[k], &e);
                g[k] += ((m >> k & 1) != 0 ? 1.0 : -1.0) * std::ldexp(1.0, e - 12);
            }
            const C3 d = neutral_display(each(g, from_logc) * beyond) - centre;
            for (std::size_t k = 0; k < 3; ++k) out[k] = std::max(out[k], std::fabs(d[k]));
        }
        return out;
    }
    // the largest change when every in-plane position moves by up to error; the reading is linear in each, so a corner is the extreme
    C3 sampler_slack(C3 colour, double error, double user_error) const {
        const C3 centre = (*this)(colour, {});
        C3 out{};
        const std::size_t user_corners = user_on ? 4 : 1;
        for (std::size_t u = 0; u < user_corners; ++u) for (std::size_t g = 0; g < 4; ++g) {
            const auto sign = [](std::size_t bit, std::size_t mask) { return (mask >> bit & 1) != 0 ? 1.0 : -1.0; };
            const C3 d = (*this)(colour, {sign(0, u) * user_error, sign(1, u) * user_error, sign(0, g) * error, sign(1, g) * error}) - centre;
            for (std::size_t k = 0; k < 3; ++k) out[k] = std::max(out[k], std::fabs(d[k]));
        }
        return out;
    }
};

}  // namespace

JAGE_TEST(grading, grading_matches_the_colour_equations_at_every_pixel) {
    // Above the toe the log slope is a power around middle grey in linear AP1.
    const C3 sample{0.8, 0.1, 0.1};
    const C3 red = aces_contrast(sample, 1.5);
    const C3 linear = mul3(spaces().ap0_ap1, mul3(spaces().rec709_ap0, sample));
    std::printf("    aces contrast of (0.8, 0.1, 0.1) at 1.5: AP1 %.4f %.4f %.4f\n", red[0], red[1], red[2]);
    for (std::size_t i = 0; i < 3; ++i) JAGE_CHECK(std::fabs(red[i] - linear[i] * std::sqrt(linear[i] / 0.18)) < 1e-12);
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("grading-tests", true);
    if (!jage::test::require_graphics_device(dev, "colour grading")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    jage::ecs::World world;
    rn::TestScene ts;
    JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.msaa = 1;
    settings.display_transform = rn::TonemappingMode::None;
    std::vector<float> plain;
    JAGE_CHECK(renderer.render_to_float(world, settings, plain, error));
    world.get<rn::Camera>(ts.camera)->post_processing = true;
    const jage::ecs::TypeId vt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Volume>()};
    const jage::ecs::Entity ve = world.create(vt);
    world.get<rn::Volume>(ve)->profile.id = 89;
    world.advance_tick();
    // a user strip whose red follows blue and whose blue follows green: a wrong flip or slice shows
    const std::uint32_t un = 8;
    std::vector<std::uint8_t> user(static_cast<std::size_t>(un * un) * un * 4);
    const auto level = [&](std::uint32_t i) { return static_cast<std::uint8_t>(i * 255 / (un - 1)); };
    for (std::uint32_t b = 0; b < un; ++b) for (std::uint32_t g = 0; g < un; ++g) for (std::uint32_t r = 0; r < un; ++r) {
        const std::size_t i = (static_cast<std::size_t>(un - 1 - g) * un * un + b * un + r) * 4;
        user[i] = level(b); user[i + 1] = level(r); user[i + 2] = level(g); user[i + 3] = 255;
    }
    renderer.bind_post_texture("test/lut-rotate", renderer.textures().add_rgba8("test/lut-rotate", un * un, un, user, false), un * un, un);
    Grid user_grid;
    user_grid.n = un;
    user_grid.at.resize(static_cast<std::size_t>(un) * un * un);
    for (std::uint32_t b = 0; b < un; ++b) for (std::uint32_t g = 0; g < un; ++g) for (std::uint32_t r = 0; r < un; ++r) user_grid.at[(b * un + g) * un + r] = C3{level(b) / 255.0, level(r) / 255.0, level(g) / 255.0};
    const auto key = [](float t, float v) { rn::CurveKey k; k.time = t; k.value = v; return k; };
    struct Case { const char* name; bool hdr; std::function<void(rn::PostSettings&)> set; bool identity = false; };
    const Case cases[] = {
        {"identity ldr", false, [](rn::PostSettings&) {}, true},
        {"identity hdr", true, [](rn::PostSettings&) {}, true},
        {"neutral overrides", false, [](rn::PostSettings& s) {
            s.color_curves.master.override = true;
            s.color_curves.red = {{{0, 0, 0, 1}, {1, 1, 1, 0}}, true};
            s.white_balance.tint = {0, true};
            s.lift_gamma_gain.gain = {{1, 1, 1, 0}, true};
        }, true},
        {"negative CDL base mixed into green", false, [](rn::PostSettings& s) {
            s.lift_gamma_gain.lift = {{0, 1, 1, 0}, true};
            s.lift_gamma_gain.gamma = {{1, 1, 1, 1}, true};
            s.lift_gamma_gain.gain = {{1, 1, 1, -1}, true};
            s.channel_mixer.green_out_red = {50, true};
        }},
        {"hdr white endpoint and overlapping ranges", true, [&](rn::PostSettings& s) {
            s.shadows_midtones_highlights.shadows_end = {1, true};
            s.shadows_midtones_highlights.highlights_start = {0, true};
            s.shadows_midtones_highlights.highlights_end = {0, true};
            s.shadows_midtones_highlights.highlights = {{1, 1, 1, 1}, true};
            s.color_curves.red = {{key(0, 0), key(0.5f, 1), key(1, 1)}, true};
        }},
        {"cool white balance, contrast, filter, hue shift, saturation", false, [](rn::PostSettings& s) { s.white_balance.temperature = {-35, true}; s.white_balance.tint = {20, true}; s.color_adjustments.contrast = {30, true}; s.color_adjustments.color_filter = {{1.0f, 0.85f, 0.7f, 1}, true}; s.color_adjustments.hue_shift = {40, true}; s.color_adjustments.saturation = {-25, true}; }},
        {"warm white balance, split toning, mixer", false, [](rn::PostSettings& s) { s.white_balance.temperature = {45, true}; s.white_balance.tint = {-30, true}; s.split_toning.shadows = {{0.2f, 0.4f, 0.9f, 1}, true}; s.split_toning.highlights = {{0.9f, 0.6f, 0.2f, 1}, true}; s.split_toning.balance = {25, true}; s.channel_mixer.red_out_red = {70, true}; s.channel_mixer.red_out_blue = {40, true}; s.channel_mixer.green_out_red = {-20, true}; s.channel_mixer.blue_out_green = {30, true}; }},
        {"shadows midtones highlights, lift gamma gain", false, [](rn::PostSettings& s) { s.shadows_midtones_highlights.shadows = {{1, 0.8f, 1.2f, 0.2f}, true}; s.shadows_midtones_highlights.midtones = {{0.9f, 1.1f, 1, -0.15f}, true}; s.shadows_midtones_highlights.highlights = {{1.2f, 1, 0.8f, 0.1f}, true}; s.shadows_midtones_highlights.shadows_end = {0.4f, true}; s.shadows_midtones_highlights.highlights_start = {0.35f, true}; s.lift_gamma_gain.lift = {{1, 0.9f, 1.1f, 0.05f}, true}; s.lift_gamma_gain.gamma = {{1.1f, 1, 0.9f, -0.1f}, true}; s.lift_gamma_gain.gain = {{0.9f, 1, 1.1f, 0.2f}, true}; }},
        {"curves", false, [&](rn::PostSettings& s) { s.color_curves.master = {{key(0, 0.05f), key(0.5f, 0.6f), key(1, 0.95f)}, true}; s.color_curves.red = {{key(0, 0), key(0.4f, 0.5f), key(1, 1)}, true}; s.color_curves.blue = {{key(0, 0.1f), key(1, 0.8f)}, true}; s.color_curves.hue_vs_hue = {{key(0.1f, 0.6f), key(0.6f, 0.4f)}, true}; s.color_curves.hue_vs_sat = {{key(0.2f, 0.8f), key(0.7f, 0.3f)}, true}; s.color_curves.sat_vs_sat = {{key(0, 0.5f), key(1, 0.7f)}, true}; s.color_curves.lum_vs_sat = {{key(0, 0.6f), key(1, 0.4f)}, true}; }},
        {"aces ldr with a user lut", false, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_lookup.texture = {"test/lut-rotate", true}; s.color_lookup.contribution = {0.75f, true}; }},
        {"hdr none with curves", true, [&](rn::PostSettings& s) { s.color_adjustments.contrast = {20, true}; s.color_adjustments.saturation = {15, true}; s.color_curves.master = {{key(0, 0), key(0.5f, 0.45f), key(1, 1)}, true}; }},
        {"hdr aces", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.contrast = {25, true}; s.color_adjustments.saturation = {20, true}; s.shadows_midtones_highlights.shadows = {{1, 0.8f, 1.2f, 0.2f}, true}; s.split_toning.shadows = {{0.3f, 0.4f, 0.8f, 1}, true}; }},
        {"hdr aces, dark and saturated, a negative hue shift", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.post_exposure = {-3, true}; s.color_adjustments.saturation = {40, true}; s.color_adjustments.hue_shift = {-50, true}; s.channel_mixer.red_out_red = {130, true}; s.channel_mixer.blue_out_blue = {130, true}; }},
        {"hdr aces, dim and half saturated", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.post_exposure = {-1.5f, true}; s.color_adjustments.saturation = {-30, true}; }},
        {"hdr aces, contrast +50, warm", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.contrast = {50, true}; s.white_balance.temperature = {60, true}; }},
        {"hdr aces, contrast -50, warm", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.contrast = {-50, true}; s.white_balance.temperature = {60, true}; }},
        {"hdr aces, saturation over luminance", true, [&](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_curves.lum_vs_sat = {{key(0, 0.1f), key(0.15f, 0.95f), key(0.5f, 0.2f), key(1, 0.8f)}, true}; }},
        {"hdr neutral", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::Neutral, true}; s.white_balance.temperature = {20, true}; }},
        {"hdr aces, post exposure -2.5, saturation +100", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::ACES, true}; s.color_adjustments.post_exposure = {-2.5f, true}; s.color_adjustments.saturation = {100, true}; }},
        {"hdr filmic", true, [](rn::PostSettings& s) { s.tonemapping.mode = {rn::TonemappingMode::Filmic, true}; s.color_adjustments.contrast = {-20, true}; }},
    };
    const std::size_t pixels = plain.size() / 4;
    const bool llvmpipe = dev->capabilities().software && dev->capabilities().device_name.find("llvmpipe") != std::string::npos;
    const double user_error = kSamplerError + (llvmpipe ? kLlvmpipeUnorm8Error : 0.0);
    for (const Case& c : cases) {
        rn::VolumeProfile prof;
        c.set(prof.settings);
        renderer.volumes().bind_profile(89, prof);
        settings.grading_hdr = c.hdr;
        std::vector<float> graded;
        JAGE_CHECK(renderer.render_to_float(world, settings, graded, error) && graded.size() == plain.size());
        if (graded.size() != plain.size()) continue;
        const Grading g(prof.settings, c.hdr);
        const Grid grid = grading_grid(g, settings.lut_size);
        if (c.identity) {
            for (const C3 sample_rgb : {C3{0, 0, 0}, C3{1, 1, 1}, C3{0.18, 0.1, 0.7}, C3{0, 1, 0}}) {
                const C3 difference = g.grade(sample_rgb) - sample_rgb;
                JAGE_CHECK(top(each(difference, [](double v) { return std::fabs(v); })) < 1e-12);
            }
        }
        const rn::ColorLookup& cl = prof.settings.color_lookup;
        const double exposure = std::exp2(f64(prof.settings.color_adjustments.post_exposure.value));
        const Lookup lookup{&grid, &user_grid, c.hdr, prof.settings.tonemapping.mode.value == rn::TonemappingMode::ACES, !c.hdr && cl.contribution.value > 0, static_cast<double>(cl.contribution.value),
                            prof.settings.tonemapping.mode.value == rn::TonemappingMode::Neutral};
        const std::size_t side = settings.width;
        std::size_t off = 0, beyond_flat = 0, shown = 0;
        double peak = 0;
        double worst_flat = 0, worst_beyond = 0;
        for (std::size_t i = 0; i < pixels; ++i) {
            const C3 colour = C3{f64(plain[i * 4]), f64(plain[i * 4 + 1]), f64(plain[i * 4 + 2])} * exposure;
            const C3 want = c.identity && !c.hdr ? each(colour, clamp01) : lookup(colour, {});
            C3 slack{};
            bool slack_known = false;
            for (std::size_t k = 0; k < 3; ++k) {
                const double got = f64(graded[i * 4 + k]), flat = 2e-4 + 5e-3 * std::fabs(want[k]), miss = std::fabs(got - want[k]);
                peak = std::max(peak, got);
                worst_flat = std::max(worst_flat, miss / flat);
                if (miss <= flat) continue;
                if (!slack_known) { slack = lookup.sampler_slack(colour, kSamplerError, user_error) + lookup.storage_slack(colour); slack_known = true; }
                ++beyond_flat;
                worst_beyond = std::max(worst_beyond, miss / (flat + slack[k]));
                if (miss <= flat + slack[k]) continue;
                ++off;
                if (shown++ < 6) std::printf("    over: pixel %zu,%zu colour %.6f %.6f %.6f channel %zu got %.7g want %.7g flat %.3g sampler %.3g\n", i % side, i / side, colour[0], colour[1], colour[2], k, got, want[k], flat, slack[k]);
            }
        }
        std::printf("    %s: %zu of %zu values off, worst %.2f of the flat tolerance, %zu above it, worst %.2f of the tolerance with the sampler term\n", c.name, off, pixels * 3, worst_flat, beyond_flat, worst_beyond);
        JAGE_CHECK(off == 0);
        if (c.identity && !c.hdr) {
            std::printf("    %s peak %.6f (sRGB %.3f)\n", c.name, peak, encode_srgb(peak) * 255);
            JAGE_CHECK(std::fabs(peak - 1) < 1e-3);
        }
    }
    jage::jobs::stop();
}

// Neutral's toe subtracts a share of the smallest channel, a crease along grey that a 32-step strip cannot interpolate: inside the
// strip a dark grey ramp rippled by several 8-bit steps; applied after it, the ramp follows the tonemap.
JAGE_TEST(grading, a_dark_grey_ramp_stays_monotonic_through_the_neutral_tonemap) {
    rn::PostSettings ps;
    ps.tonemapping.mode = {rn::TonemappingMode::Neutral, true};
    const Grading g(ps, true);
    const Grid grid = grading_grid(g, 32);
    Grid baked = grid;
    for (C3& c : baked.at) c = neutral_display(each(c, from_logc));
    const Lookup after{&grid, &grid, true, false, false, 0.0, true};
    const Lookup inside{&baked, &baked, true, false, false, 0.0, false};
    // a grey and a sky-tinted grey from black to 3 % of white in linear steps of 1e-5, in 8-bit sRGB steps
    const auto measure = [](const Lookup& lookup, C3 tint, double& worst_error, double& worst_drop) {
        worst_error = 0;
        worst_drop = 0;
        C3 last{};
        for (int i = 0; i <= 3000; ++i) {
            const C3 colour = tint * (i * 1e-5);
            const C3 got = each(lookup(colour, {}), [](double v) { return encode_srgb(std::clamp(v, 0.0, 1.0)) * 255; });
            const C3 want = each(neutral_display(colour), [](double v) { return encode_srgb(std::clamp(v, 0.0, 1.0)) * 255; });
            for (std::size_t k = 0; k < 3; ++k) {
                worst_error = std::max(worst_error, std::fabs(got[k] - want[k]));
                if (i > 0) worst_drop = std::max(worst_drop, last[k] - got[k]);
            }
            last = got;
        }
    };
    for (const C3 tint : {C3{1, 1, 1}, C3{0.8, 0.9, 1.1}}) {
        double error_after = 0, drop_after = 0, error_inside = 0, drop_inside = 0;
        measure(after, tint, error_after, drop_after);
        measure(inside, tint, error_inside, drop_inside);
        std::printf("    tint %.1f %.1f %.1f: inside the strip off by %.2f steps, falling by %.2f; after it off by %.3f, falling by %.4f\n", tint[0], tint[1], tint[2], error_inside, drop_inside, error_after, drop_after);
        JAGE_CHECK(drop_after <= 1e-6 && error_after < 1.0);
    }
}

// Two unlit squares turned by 7 and 31 degrees on black, seen from above: edges of every slope and no texture.
JAGE_TEST(grading, fxaa_lies_nearer_a_sixteen_sample_truth_than_no_anti_aliasing_on_aliased_edges) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("grading-fxaa", true);
    if (!jage::test::require_graphics_device(dev, "FXAA")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const std::uint32_t plane = renderer.meshes().add_primitive("fxaa/plane", rn::make_plane(1, 1));
    rn::GpuMaterial m;
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.8f; m.flags = rn::kUnlit; m.sampler = renderer.textures().sampler();
    renderer.bind_material(0x7AF0002, renderer.materials().add("fxaa/white", m, "Unlit", false, false));
    renderer.bind_mesh(0x7AF0001, plane);
    for (const float turn : {7.0f, 31.0f}) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(e)->position = {turn < 10.0f ? -0.9f : 0.9f, 0, 0};
        world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(0, turn, 0);
        world.get<jage::scene::Transform>(e)->scale = {1.1f, 1, 1.1f};
        world.get<rn::MeshRenderer>(e)->mesh.id = 0x7AF0001; world.get<rn::MeshRenderer>(e)->material.id = 0x7AF0002;
    }
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0, 6, 0};
    world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->orthographic = true; c->ortho_size = 1; c->msaa = 1; c->post_processing = true;
    c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
    world.advance_tick();
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = 160; settings.height = 90; settings.msaa = 1; settings.shadows = false;
    settings.post = true; settings.post_effects = false; settings.auto_exposure = false;
    settings.display_transform = rn::TonemappingMode::Neutral;
    const std::size_t pixels = static_cast<std::size_t>(settings.width) * settings.height;
    // the mean of a 4 x 4 grid of offset frames, in display levels
    std::vector<double> truth(pixels * 3, 0.0);
    std::vector<float> px;
    rn::RenderSettings offset = settings;
    offset.reference_offset = true;
    for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i) {
        offset.reference_offset_pixels[0] = (static_cast<float>(i) + 0.5f) / 4.0f - 0.5f;
        offset.reference_offset_pixels[1] = (static_cast<float>(j) + 0.5f) / 4.0f - 0.5f;
        JAGE_CHECK(renderer.render_to_float(world, offset, px, error));
        if (px.size() != pixels * 4) return;
        for (std::size_t k = 0; k < pixels; ++k) for (std::size_t c3 = 0; c3 < 3; ++c3) truth[k * 3 + c3] += clamp01(f64(px[k * 4 + c3])) / 16.0;
    }
    for (double& v : truth) v = encode_srgb(v) * 255.0;
    const auto distance = [&](rn::AaMethod method) {
        rn::RenderSettings s = settings;
        s.aa_method = method;
        if (!renderer.render_to_float(world, s, px, error) || px.size() != pixels * 4) return 1e9;
        double sum = 0;
        for (std::size_t k = 0; k < pixels; ++k) for (std::size_t c3 = 0; c3 < 3; ++c3) sum += std::fabs(encode_srgb(clamp01(f64(px[k * 4 + c3]))) * 255.0 - truth[k * 3 + c3]);
        return sum / static_cast<double>(pixels * 3);
    };
    const double none = distance(rn::AaMethod::None), fxaa = distance(rn::AaMethod::Fxaa);
    std::printf("    mean distance from the truth in levels: no anti-aliasing %.3f, FXAA %.3f\n", none, fxaa);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    JAGE_CHECK(fxaa < none * 0.75);
    world.destroy_all();
}
