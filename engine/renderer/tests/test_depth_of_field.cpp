// The bokeh of the depth of field (manual 15, "Depth of field") on pictures and depths of the test's own.
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/depth_of_field.hpp"

namespace r = jage::rhi;
namespace rg = jage::rendergraph;
namespace rn = jage::renderer;

namespace {
constexpr double kFrame = 0.024;  // metres: the height of a 36 x 24 mm frame

struct Bench {
    std::unique_ptr<r::Device> device = jage::test::try_create_native_device("depth-of-field-tests", true);
    std::unique_ptr<rn::Renderer> renderer;
    Bench() {
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        const bool ok = renderer->init(error);
        JAGE_CHECK(ok);
        if (!ok) { std::printf("    %s\n", error.c_str()); renderer.reset(); }
    }
};
Bench& bench() { static Bench b; return b; }
bool ready() { return jage::test::require_graphics_device(bench().device, "renderer") && bench().renderer != nullptr; }

using Pixels = std::function<float(std::uint32_t, std::uint32_t)>;
struct Picture {
    std::uint32_t width = 0, height = 0;
    std::vector<double> red;
    [[nodiscard]] double at(std::uint32_t x, std::uint32_t y) const { return red[static_cast<std::size_t>(y) * width + x]; }
};

double from_half(std::uint16_t h) {
    const int exponent = (h >> 10) & 31;
    const double mantissa = h & 1023;
    const double v = exponent == 0 ? std::ldexp(mantissa, -24) : std::ldexp(mantissa + 1024, exponent - 25);
    return (h & 0x8000) != 0 ? -v : v;
}

// Zero or a normal value exact in sixteen bits, up to 65504; 65536 is infinity.
std::uint16_t to_half(float v) {
    int exponent = 0;
    const float fraction = std::frexp(v, &exponent);
    if (fraction == 0.0f) return 0;
    return static_cast<std::uint16_t>(((exponent + 14) << 10) + static_cast<int>((fraction * 2 - 1) * 1024));
}

template <typename Texel, typename Of>
r::TextureHandle upload(r::Device& device, r::Format format, std::uint32_t width, std::uint32_t height, const Of& of) {
    std::vector<Texel> texels(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0; y < height; ++y) for (std::uint32_t x = 0; x < width; ++x) texels[static_cast<std::size_t>(y) * width + x] = of(x, y);
    r::TextureDesc td;
    td.width = width; td.height = height;
    td.format = format;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    return device.create_texture(td, {reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * sizeof(Texel)});
}

// Runs passes over a picture (values exact in sixteen bits) and its view depth in metres, and reads the red of what they leave in `out`.
using Passes = std::function<void(rg::Graph&, rg::TextureId picture, rg::TextureId depth, rg::TextureId out)>;
bool draw(std::uint32_t width, std::uint32_t height, const Pixels& picture, const Pixels& depth, const Passes& passes, Picture& out) {
    r::Device& device = *bench().device;
    const r::TextureHandle colour = upload<std::uint16_t>(device, r::Format::R16Float, width, height, [&](std::uint32_t x, std::uint32_t y) { return to_half(picture(x, y)); });
    const r::TextureHandle metres = upload<float>(device, r::Format::R32Float, width, height, depth);
    r::TextureDesc td;
    td.width = width; td.height = height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    const r::TextureHandle target = device.create_texture(td);
    const std::uint32_t pitch = r::texture_copy_pitch(width * 8);
    r::BufferDesc bd;
    bd.size = static_cast<std::uint64_t>(pitch) * height;
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const r::BufferHandle readback = device.create_buffer(bd);
    bool ok = colour.valid() && metres.valid() && target.valid() && readback.valid();
    if (ok) {
        rg::Graph graph(device);
        device.begin_frame();
        graph.begin();
        const rg::TextureId result = graph.import_texture(target, r::ResourceState::Common, "result");
        passes(graph, graph.import_texture(colour, r::ResourceState::ShaderRead, "picture"), graph.import_texture(metres, r::ResourceState::ShaderRead, "view-depth"), result);
        graph.export_resource(result, r::ResourceState::CopySource);
        ok = graph.compile();
        if (ok) graph.execute();
        device.end_frame();
        device.wait_idle();
        graph.release();
    }
    if (ok) {
        r::CommandList* list = device.create_command_list(r::QueueType::Graphics, "depth of field readback");
        list->begin();
        list->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
        list->end();
        r::CommandList* lists[] = {list};
        device.wait(r::QueueType::Graphics, device.submit(r::QueueType::Graphics, lists));
        device.destroy_command_list(list);
        const auto* bytes = static_cast<const std::uint8_t*>(device.map(readback));
        ok = bytes != nullptr;
        out.width = width; out.height = height;
        out.red.assign(static_cast<std::size_t>(width) * height, 0.0);
        for (std::uint32_t y = 0; ok && y < height; ++y) for (std::uint32_t x = 0; x < width; ++x) {
            std::uint16_t half = 0;
            std::memcpy(&half, bytes + static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * 8, sizeof half);
            out.red[static_cast<std::size_t>(y) * width + x] = from_half(half);
        }
        if (ok) device.unmap(readback);
    }
    if (colour.valid()) device.destroy(colour);
    if (metres.valid()) device.destroy(metres);
    if (target.valid()) device.destroy(target);
    if (readback.valid()) device.destroy(readback);
    JAGE_CHECK(ok);
    return ok;
}

// The whole effect, copied out by the bloom's prefilter without a threshold or a limit, so an infinite pixel comes out infinite or black.
bool blur(const rn::DepthOfField& lens, std::uint32_t width, std::uint32_t height, const Pixels& picture, const Pixels& depth, Picture& out) {
    rn::Renderer& renderer = *bench().renderer;
    std::string error;
    rn::Renderer::PostProgram* copy = renderer.fullscreen_program("post_bloom.slang", "fsPrefilter", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    JAGE_CHECK(copy != nullptr);
    if (copy == nullptr) return false;
    return draw(width, height, picture, depth, [&](rg::Graph& graph, rg::TextureId colour, rg::TextureId metres, rg::TextureId target) {
        const rg::TextureId blurred = renderer.add_depth_of_field(graph, colour, metres, lens, width, height);
        renderer.add_fullscreen_pass(graph, "copy", copy, {blurred}, target, width, height, [](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
            struct P { std::uint32_t source, sampler, low, hq; float texel[4]; float params[4]; float params2[4]; } p{};
            p.source = idx[0]; p.sampler = sampler; p.params[2] = std::numeric_limits<float>::infinity();
            std::memcpy(push, &p, sizeof p);
            return sizeof p;
        });
    }, out);
}

rn::DepthOfField lens_of(double focal_mm, double f_number, double focus) {
    rn::DepthOfField lens;
    lens.mode = {rn::DepthOfFieldMode::Bokeh, true};
    lens.focal_length = {static_cast<float>(focal_mm), true};
    lens.aperture = {static_cast<float>(f_number), true};
    lens.focus_distance = {static_cast<float>(focus), true};
    return lens;
}

// The circle of confusion of a thin lens in metres on the frame, by Gauss's image distances: the cone behind an aperture of diameter
// focal / N closes at the point's image, and the frame stands where the focus has its image. Negative in front of the focus.
double circle(double focal_mm, double f_number, double focus, double distance) {
    const double f = focal_mm / 1000;
    const auto image = [f](double object) { return std::isinf(object) ? f : f * object / (object - f); };
    return f / f_number * (image(focus) - image(distance)) / image(distance);
}

// The f-number of a 100 mm lens focused at 2 m that draws a point at `distance` as a disk of `diameter` pixels.
double f_number_for(double diameter, double distance, std::uint32_t height) { return std::abs(circle(100, 1, 2, distance)) / kFrame * height / diameter; }

// Four standard deviations of an edge between two halves, the mean of an edge on a texel of the half resolution and one inside it: a disk's diameter.
double edge_width(double diameter, bool high_quality) {
    constexpr std::uint32_t kWidth = 96, kHeight = 160;
    rn::DepthOfField lens = lens_of(100, f_number_for(diameter, 8, kHeight), 2);
    lens.high_quality_sampling = {high_quality, true};
    double variance = 0;
    for (const std::uint32_t edge : {48u, 49u}) {
        Picture p;
        if (!blur(lens, kWidth, kHeight, [edge](std::uint32_t x, std::uint32_t) { return x < edge ? 0.0f : 1.0f; }, [](std::uint32_t, std::uint32_t) { return 8.0f; }, p)) return 0;
        double sum = 0, mean = 0, square = 0;
        for (std::uint32_t x = 0; x + 1 < kWidth; ++x) {
            const double rise = p.at(x + 1, kHeight / 2) - p.at(x, kHeight / 2);
            sum += rise; mean += rise * x; square += rise * x * x;
        }
        variance += 0.5 * (square / sum - mean / sum * (mean / sum));
    }
    return 4 * std::sqrt(variance);
}
}  // namespace

JAGE_TEST(dof, the_circle_of_confusion_is_the_lens_equations) {
    if (!ready()) return;
    constexpr std::uint32_t kHeight = 1080;  // the lens serves a picture of this height, the strip samples eight of its depths
    struct Lens { double focal, f_number, focus, nearest, farthest; };
    const Lens lenses[] = {{50, 5.6, 10, 0.9, 1000}, {50, 2.8, 3, 1.6, 1000}, {85, 4, 1, 0.92, 1.12}, {50, 8, 0.5, 0.42, 0.62}, {200, 4, 40, 15, 400}, {50, 2.8, std::numeric_limits<double>::infinity(), 0.9, 1000}};
    std::string error;
    rn::Renderer::PostProgram* program = bench().renderer->fullscreen_program("post_dof.slang", "fsCoc", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    JAGE_CHECK(program != nullptr);
    if (program == nullptr) return;
    for (const Lens& l : lenses) {
        const rn::DepthOfField lens = lens_of(l.focal, l.f_number, l.focus);
        const auto distance = [&](std::uint32_t x) { return static_cast<float>(l.nearest * std::pow(l.farthest / l.nearest, x / 7.0)); };
        Picture p;
        if (!draw(8, 1, [](std::uint32_t, std::uint32_t) { return 0.0f; }, [&](std::uint32_t x, std::uint32_t) { return distance(x); },
                  [&](rg::Graph& graph, rg::TextureId colour, rg::TextureId metres, rg::TextureId target) {
                      bench().renderer->add_fullscreen_pass(graph, "coc", program, {colour, metres}, target, 8, 1, [&](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
                          rn::DofPush d = rn::dof_push(lens, kHeight, 8, 1);
                          d.source = idx[0]; d.depth = idx[1]; d.sampler = sampler;
                          std::memcpy(push, &d, sizeof d);
                          return sizeof d;
                      });
                  }, p)) return;
        const double largest = static_cast<double>(rn::dof_push(lens, kHeight, 8, 1).texel[3]);  // texels of the half resolution
        for (std::uint32_t x = 0; x < 8; ++x) {
            const double drawn = p.at(x, 0) * largest * 4 / kHeight;  // two texels a radius and two pixels a texel, over the picture's height
            const double expected = circle(l.focal, l.f_number, l.focus, static_cast<double>(distance(x))) / kFrame;
            const bool same = std::abs(p.at(x, 0)) < 1 && std::abs(drawn - expected) <= 0.01 * std::abs(expected) + 1e-6;
            if (!same) std::printf("    f %g mm, f/%g, focus %g m, point at %g m: diameter %.6f of the height, the equation gives %.6f\n", l.focal, l.f_number, l.focus, static_cast<double>(distance(x)), drawn, expected);
            JAGE_CHECK(same);
        }
    }
}

JAGE_TEST(dof, a_blurred_edge_is_as_wide_as_the_true_disks_at_every_size) {
    if (!ready()) return;
    for (const bool high_quality : {false, true}) {
        std::printf("    %s quality, drawn width over the disk's:", high_quality ? "high" : "low");
        for (const double diameter : {1.0, 2.0, 3.0, 4.0, 7.0, 14.0}) {
            const double ratio = edge_width(diameter, high_quality) / diameter;
            std::printf(" %g px %.3f", diameter, ratio);
            JAGE_CHECK(ratio > 0.95 && ratio < 1.05);
        }
        std::printf("\n");
    }
    // the focus travels: a quarter of a pixel more of the disk widens the edge by about as much, with no step and no halt
    double before = edge_width(0.5, false), least = 1, largest = 0;
    for (double diameter = 0.75; diameter <= 9; diameter += 0.25) {
        const double now = edge_width(diameter, false);
        least = std::min(least, now - before); largest = std::max(largest, now - before);
        before = now;
    }
    std::printf("    a quarter of a pixel moves the edge by %.3f to %.3f pixels\n", least, largest);
    JAGE_CHECK(least > 0.12 && largest < 0.45);
}

JAGE_TEST(dof, a_highlight_shows_the_aperture_upright_behind_the_focus_and_upside_down_in_front) {
    if (!ready()) return;
    constexpr std::uint32_t kSize = 128;
    const Pixels point = [](std::uint32_t x, std::uint32_t y) { return x / 2 == 32 && y / 2 == 32 ? 1024.0f : 0.0f; };
    const auto shape = [&](float distance, int blades, float curvature, float rotation, Picture& p) {
        rn::DepthOfField lens = lens_of(100, f_number_for(12, static_cast<double>(distance), kSize), 2);
        lens.blade_count = {blades, true}; lens.blade_curvature = {curvature, true}; lens.blade_rotation = {rotation, true};
        return blur(lens, kSize, kSize, point, [distance](std::uint32_t, std::uint32_t) { return distance; }, p);
    };
    // the light above the point's middle line over the light below it, on the two middle columns
    const auto up_over_down = [&](const Picture& p) {
        double up = 0, down = 0;
        for (std::uint32_t k = 1; k <= 10; ++k) { up += p.at(64, 64 - k) + p.at(65, 64 - k); down += p.at(64, 65 + k) + p.at(65, 65 + k); }
        return up / down;
    };
    // the direction of the five corners, in degrees clockwise from up: the fifth angular moment of the light around the point
    const auto corner = [](const Picture& p) {
        std::complex<double> sum = 0;
        for (std::uint32_t y = 48; y < 82; ++y) for (std::uint32_t x = 48; x < 82; ++x) {
            const std::complex<double> at(64.5 - y, x - 64.5);
            sum += p.at(x, y) * at * at * at * at * at;
        }
        return std::arg(sum) * 180 / 3.14159265358979 / 5;
    };
    Picture disk, behind, front, turned, slightly;
    if (!shape(8, 5, 1, 0, disk) || !shape(8, 5, 0, 0, behind) || !shape(1.2f, 5, 0, 0, front) || !shape(8, 5, 0, 180, turned) || !shape(8, 5, 0, 20, slightly)) return;
    double peak = 0, light = 0, mirrored = 0, rotated = 0;
    for (const double v : behind.red) { peak = std::max(peak, v); light += v; }
    for (std::uint32_t y = 40; y < 90; ++y) for (std::uint32_t x = 40; x < 90; ++x) {
        mirrored = std::max(mirrored, std::abs(behind.at(x, y) - front.at(129 - x, 129 - y)));
        rotated = std::max(rotated, std::abs(behind.at(x, y) - turned.at(129 - x, 129 - y)));
    }
    std::printf("    light above over below: round %.3f, five blades %.3f, in front %.3f; turned by 180 degrees %.4f and %.4f of the peak apart, by 20 degrees a corner at %.1f\n",
                up_over_down(disk), up_over_down(behind), up_over_down(front), mirrored / peak, rotated / peak, corner(slightly));
    JAGE_CHECK(std::abs(up_over_down(disk) - 1) < 0.01);
    JAGE_CHECK(up_over_down(behind) > 1.1 && up_over_down(front) < 1 / 1.1);
    JAGE_CHECK(mirrored < 0.02 * peak && rotated < 0.02 * peak);
    JAGE_CHECK(std::abs(corner(behind)) < 3 && std::abs(corner(slightly) - 20) < 3);  // clockwise; the other way round the corner stands at -20
    JAGE_CHECK(std::abs(light / 4096 - 1) < 0.02);  // the highlight spreads the point's light and adds none
}

JAGE_TEST(dof, an_object_in_focus_keeps_its_outline_before_a_blurred_wall) {
    if (!ready()) return;
    constexpr std::uint32_t kSize = 128;
    for (const std::uint32_t edge : {64u, 65u}) {  // between two texels of the half resolution and inside one
        const auto drawn = [&](float object, float wall, Picture& p) {
            return blur(lens_of(100, f_number_for(10, 8, kSize), 2), kSize, kSize, [=](std::uint32_t x, std::uint32_t) { return x < edge ? object : wall; },
                        [edge](std::uint32_t x, std::uint32_t) { return x < edge ? 2.0f : 8.0f; }, p);
        };
        Picture bright, dark;
        if (!drawn(16, 0, bright) || !drawn(0, 1, dark)) return;
        for (std::uint32_t x = 0; x < edge; ++x) JAGE_CHECK(bright.at(x, 64) == 16.0 && dark.at(x, 64) == 0.0);
        double glow = 0, shade = 0;
        for (std::uint32_t x = edge; x < kSize; ++x) { glow = std::max(glow, bright.at(x, 64)); shade = std::max(shade, 1 - dark.at(x, 64)); }
        if (!(glow < 0.01 * 16 && shade < 0.01)) std::printf("    edge at %u: an object of brightness 16 leaves up to %.3f on the wall, a dark one takes up to %.3f of it\n", edge, glow, shade);
        JAGE_CHECK(glow < 0.01 * 16 && shade < 0.01);
    }
}

JAGE_TEST(dof, the_brightest_light_of_sixteen_bits_stays_finite) {
    if (!ready()) return;
    constexpr std::uint32_t kSize = 128;
    // eight columns in focus, then disks of 3.6 to 6.6 pixels that grow by half a percent a pixel
    const rn::DepthOfField lens = lens_of(100, f_number_for(4.8, 4, kSize), 2);
    const Pixels depth = [](std::uint32_t x, std::uint32_t) { return x < 8 ? 2.0f : 2 / (1 - 0.5f * std::pow(1.005f, static_cast<float>(x) - 64)); };
    for (const bool infinite : {false, true}) {  // a flat field, and one with an infinite pixel in every sixteen by sixteen
        Picture p;
        if (!blur(lens, kSize, kSize, [infinite](std::uint32_t x, std::uint32_t y) { return infinite && x % 16 == 4 && y % 16 == 4 ? 65536.0f : 65504.0f; }, depth, p)) return;
        std::size_t outside = 0;
        for (const double v : p.red) outside += v > 64000 && v <= 65504 ? 0u : 1u;
        if (outside != 0) std::printf("    a field of 65504%s: %zu of %zu pixels are infinite, undefined or black\n", infinite ? " with infinite pixels" : "", outside, p.red.size());
        JAGE_CHECK(outside == 0);
    }
}

JAGE_TEST(dof, no_seam_stands_where_a_near_blur_meets_a_far_one) {
    if (!ready()) return;
    constexpr std::uint32_t kWidth = 128, kHeight = 256;
    const rn::DepthOfField lens = lens_of(100, f_number_for(20, 5, kHeight), 2);  // disks of 20 pixels at 1.25 m and at 5 m
    for (const std::uint32_t edge : {64u, 65u}) {
        Picture p;
        if (!blur(lens, kWidth, kHeight, [](std::uint32_t, std::uint32_t y) { return y / 4 % 2 == 0 ? 1.0f : 0.0f; }, [edge](std::uint32_t x, std::uint32_t) { return x < edge ? 1.25f : 5.0f; }, p)) return;
        double contrast = 0;
        for (std::uint32_t x = edge - 6; x < edge + 6; ++x) {
            double darkest = 1, brightest = 0;
            for (std::uint32_t y = 120; y < 136; ++y) { darkest = std::min(darkest, p.at(x, y)); brightest = std::max(brightest, p.at(x, y)); }
            contrast = std::max(contrast, brightest - darkest);
        }
        if (!(contrast < 0.15)) std::printf("    edge at %u: the stripes across it keep %.2f of their contrast\n", edge, contrast);
        JAGE_CHECK(contrast < 0.15);
    }
}

JAGE_TEST(dof, a_blend_to_a_camera_focused_at_infinity_draws_the_lens_to_its_end) {
    constexpr float volume = 4;
    for (const float weight : {0.0f, 0.5f, 0.9f, 1.0f}) {
        rn::ViewOverride view;
        view.active = true;
        view.focus_distance = std::numeric_limits<float>::infinity(); view.focus_weight = weight;
        const double focus = weight < 1 ? static_cast<double>(volume / (1 - weight)) : std::numeric_limits<double>::infinity();
        rn::DepthOfField lens = lens_of(50, 2.8, 0);
        lens.focus_distance = {rn::blended_focus(view, volume), true};
        const rn::DofPush d = rn::dof_push(lens, 1080, 8, 1);
        const double drawn = static_cast<double>((2 - d.params[0]) / 2 * d.params[1] * d.texel[3]) * 4 / 1080;  // the shader's circle of a point at 2 m
        const double expected = circle(50, 2.8, focus, 2) / kFrame;
        const bool same = std::abs(drawn - expected) <= 0.01 * std::abs(expected);
        if (!same) std::printf("    %g of the way to infinity: the diameter is %.6f of the height, the equation gives %.6f\n", static_cast<double>(weight), drawn, expected);
        JAGE_CHECK(same);
    }
}
