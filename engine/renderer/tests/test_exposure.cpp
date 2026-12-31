#include "jage/renderer/exposure_scene.hpp"
#include "jage/renderer/impostor_scene.hpp"
#include "jage/renderer/hlod_scene.hpp"
// Photometric lights, the EV100 camera, auto exposure, exposure volumes and the display transforms (manual 15, "Light units and exposure").
#include <algorithm>
#include <bit>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/exposure.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "graph_fixtures.hpp"

namespace rn = jage::renderer;
namespace sc = jage::schema;
namespace js = jage::core::json;

namespace {
constexpr double kPi = 3.14159265358979323846;

struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };

template <typename T> bool read_component(const char* type, const char* text, T& out) {
    const sc::Type* t = sc::find_type(type);
    js::Value v;
    js::ParseError e;
    std::vector<sc::Issue> issues;
    return t != nullptr && js::parse(text, v, e) && sc::from_json(*t, v, &out, issues) && issues.empty();
}

rn::ExposureHistogram histogram_of(std::initializer_list<std::pair<double, double>> evs_and_pixels) {
    rn::ExposureHistogram h;
    for (const auto& [ev, pixels] : evs_and_pixels) {
        const double t = (ev - rn::kExposureHistogramMinEv) * rn::kExposureBinsPerEv;
        const auto bin = static_cast<std::size_t>(t);
        const auto position = static_cast<std::uint32_t>((t - std::floor(t)) * 256.0);
        const auto weight = static_cast<std::uint32_t>(pixels * 16.0);
        h.weight[bin] += weight;
        h.position[bin] += position * weight;
    }
    return h;
}

// the frames of a walk where the target held still for `hold` seconds, from `from` to `to` seconds
struct Segment { std::size_t first = 0, last = 0; };
Segment segment(const rn::ExposureWalk& w, double from, double to) {
    Segment s{w.frames.size(), 0};
    for (std::size_t i = 0; i < w.frames.size(); ++i) if (w.frames[i].seconds >= from && w.frames[i].seconds < to) { s.first = std::min(s.first, i); s.last = i; }
    return s;
}

// the largest distance of a segment's EV100 from the exponential through its first frame towards its target with time constant tau
double adaptation_error(const rn::ExposureWalk& w, Segment s, double tau) {
    const double target = static_cast<double>(w.frames[s.last].target_ev100), ev0 = static_cast<double>(w.frames[s.first].ev100), t0 = w.frames[s.first].seconds;
    double worst = 0;
    for (std::size_t i = s.first; i <= s.last; ++i) {
        const double model = target + (ev0 - target) * std::exp(-(w.frames[i].seconds - t0) / tau);
        worst = std::max(worst, std::fabs(static_cast<double>(w.frames[i].ev100) - model));
    }
    return worst;
}

// An orthographic camera in Auto looking down at unlit planes over a solid background; a higher plane covers a lower one.
struct Flat {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity cam;
    std::uint32_t plane = 0;
    std::uint64_t next = 79000;
    rn::RenderSettings s = rn::test_scene_settings();
    std::vector<float> px;
    std::string error;
    bool ok = false;
    Flat() {
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error)) return;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        plane = renderer->meshes().add_primitive("flat/plane", rn::make_plane(40, 1));
        cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0, 6, 0};
        world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->orthographic = true; c->ortho_size = 2; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        c->exposure_mode = rn::ExposureMode::Auto;
        s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false;
        world.advance_tick();
        ok = true;
    }
    ~Flat() { world.destroy_all(); renderer.reset(); }
    rn::Camera& camera() { return *world.get<rn::Camera>(cam); }
    jage::ecs::Entity unlit(float value, float y = 0) {
        rn::GpuMaterial m;
        m.base_color[0] = m.base_color[1] = m.base_color[2] = value; m.flags = rn::kUnlit;
        return add(m, "Unlit", y);
    }
    jage::ecs::Entity add(rn::GpuMaterial m, const char* shader, float y = 0) {
        m.sampler = renderer->textures().sampler();
        const std::uint32_t mat = renderer->materials().add("flat/" + std::to_string(next), m, shader, false, false);
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(e)->position = {0, y, 0};
        world.get<rn::MeshRenderer>(e)->mesh.id = next; world.get<rn::MeshRenderer>(e)->material.id = next + 1;
        renderer->bind_mesh(next, plane); renderer->bind_material(next + 1, mat);
        next += 2;
        world.advance_tick();
        return e;
    }
    jage::ecs::Entity volume(const char* effects, std::uint64_t id) {
        rn::VolumeProfile p;
        js::Value v;
        js::ParseError e;
        const std::string text = std::string("{\"format\": \"jage-volume-profile\", \"effects\": ") + effects + "}";
        JAGE_CHECK(js::parse(text, v, e) && p.from_json(v, error));
        renderer->volumes().bind_profile(id, p);
        const jage::ecs::Entity ve = world.create<jage::scene::Transform, rn::Volume>();
        world.get<rn::Volume>(ve)->profile.id = id;
        world.advance_tick();
        return ve;
    }
    // frame f of a 30 fps sequence
    bool frame(int f) { s.time_seconds = f / 30.0; return renderer->render_to_float(world, s, px, error); }
    double at(std::uint32_t x, std::uint32_t y) const { return static_cast<double>(px[(static_cast<std::size_t>(y) * s.width + x) * 4u + 1u]); }
    double centre() const { return at(s.width / 2, s.height / 2); }
    double ev() const { return static_cast<double>(renderer->stats().exposure_ev100); }
};
// middle grey of an unlit value: the EV100 auto exposure meters for it
double grey_ev100(double value) { return std::log2(value * rn::kReferenceLuminance / (0.18 * 1.2)); }
}  // namespace

JAGE_TEST(exposure, photometric_units_convert_through_the_reference_exposure) {
    rn::link_renderer_components();
    // EV100 of the sunny-16 rule: f/16, 1/125 s, ISO 100
    JAGE_CHECK(std::fabs(rn::ev100_from_settings(16, 1.0 / 125, 100) - 14.966) < 0.001);
    JAGE_CHECK(std::fabs(rn::ev100_from_settings(16, 1.0 / 125, 400) - 12.966) < 0.001);
    JAGE_CHECK(rn::pre_exposure(15) == 1.0 && rn::pre_exposure(14) == 2.0 && std::fabs(rn::max_luminance(15) - 39321.6) < 1e-6);
    // a white Lambertian surface under 100000 lux has 100000 / pi cd/m2: the light record carries it over the reference luminance
    rn::Light sun;
    sun.kind = rn::LightKind::Directional; sun.intensity = 100000;
    JAGE_CHECK(std::fabs(static_cast<double>(rn::light_shader_intensity(sun)) - 100000.0 / (kPi * 39321.6)) < 1e-7);
    // 800 lm in every direction is 63.66 cd, the same for a spot of any cone
    rn::Light lamp;
    lamp.unit = rn::LightUnit::Lumen; lamp.intensity = 800;
    JAGE_CHECK(std::fabs(rn::light_candela(lamp) - 800.0 / (4 * kPi)) < 1e-9);
    lamp.kind = rn::LightKind::Spot; lamp.spot_angle = 20;
    JAGE_CHECK(std::fabs(rn::light_candela(lamp) - 800.0 / (4 * kPi)) < 1e-9);
    // a scene of the old units keeps its record values to float precision at the reference exposure
    for (const float old : {1.0f, 2.5f, 6.0f, 12.0f, 0.3f}) {
        rn::Light l;
        l.kind = rn::LightKind::Point;
        rn::set_reference_intensity(l, old);
        JAGE_CHECK(std::fabs(rn::light_shader_intensity(l) / old - 1.0f) < 2e-7f && l.unit == rn::LightUnit::Candela);
    }
    // the average luminance a camera meters to middle grey: 2^EV100 x 0.18 x 1.2
    JAGE_CHECK(std::fabs(rn::ev100_for_average_luminance(0.18 * 1.2 * 32768.0) - 15.0) < 1e-9);
}

JAGE_TEST(exposure, version_1_lights_and_cameras_migrate_to_the_same_image) {
    rn::link_renderer_components();
    const sc::Type* lt = sc::find_type("Light");
    const sc::Type* ct = sc::find_type("Camera");
    JAGE_CHECK(lt != nullptr && lt->version == 2 && ct != nullptr && ct->version == 2);
    rn::Light point, bare;
    JAGE_CHECK(read_component("Light", "{\"kind\": \"Point\", \"intensity\": 6}", point));
    JAGE_CHECK(point.unit == rn::LightUnit::Candela && rn::light_shader_intensity(point) == 6.0f);
    JAGE_CHECK(read_component("Light", "{\"kind\": \"Directional\"}", bare) && rn::light_shader_intensity(bare) == 1.0f);  // version 1's default intensity 1
    rn::Light current;
    JAGE_CHECK(read_component("Light", "{\"$v\": 2, \"kind\": \"Point\", \"intensity\": 800, \"unit\": \"Lumen\"}", current) && current.intensity == 800.0f);
    rn::Camera plain, bright, now;
    JAGE_CHECK(read_component("Camera", "{\"fov\": 50}", plain) && plain.exposure_mode == rn::ExposureMode::Fixed && plain.ev100 == 15.0f);
    JAGE_CHECK(read_component("Camera", "{\"exposure\": 2}", bright) && std::fabs(bright.ev100 - 14.0f) < 1e-6f);  // twice as bright is one stop down
    JAGE_CHECK(read_component("Camera", "{\"$v\": 2, \"exposure_mode\": \"Auto\", \"ev100\": 9}", now) && now.exposure_mode == rn::ExposureMode::Auto && now.ev100 == 9.0f);
    rn::Camera physical;
    physical.exposure_mode = rn::ExposureMode::Physical; physical.aperture = 2.8f; physical.shutter = 1.0f / 60; physical.iso = 800; physical.exposure_compensation = 1;
    JAGE_CHECK(std::fabs(rn::camera_ev100(physical) - (std::log2(2.8 * 2.8 * 60) - 3.0 - 1.0)) < 1e-5);
}

JAGE_TEST(exposure, the_histogram_window_meters_its_percentiles_and_adaptation_follows_its_time_constants) {
    // 60 % of the pixels at EV100 4, 30 % at 8, 10 % at 15: the 40-90 % window holds two fifths at 4 and three fifths at 8
    const rn::ExposureHistogram h = histogram_of({{4.1, 600}, {8.1, 300}, {15.1, 100}});
    const rn::ExposureMetering m = rn::meter_exposure(h, 40, 90);
    std::printf("    window mean %.4f over %.0f pixels\n", m.mean_ev100, m.weight);
    JAGE_CHECK(m.valid && std::fabs(m.weight - 1000) < 1e-9 && std::fabs(m.mean_ev100 - (2 * 4.1 + 3 * 8.1) / 5) < 0.01);
    JAGE_CHECK(std::fabs(rn::meter_exposure(h, 0, 100).mean_ev100 - (0.6 * 4.1 + 0.3 * 8.1 + 0.1 * 15.1)) < 0.01);
    JAGE_CHECK(!rn::meter_exposure(rn::ExposureHistogram{}, 40, 90).valid);
    rn::Exposure ex;
    ex.min_ev100.value = 2; ex.max_ev100.value = 12; ex.compensation.value = 1;
    JAGE_CHECK(rn::exposure_target(15, ex) == 11.0 && rn::exposure_target(-3, ex) == 1.0 && rn::exposure_target(6, ex) == 5.0);
    // an exponential towards the target: 63 % of a step after one time constant, the brighter and darker constants by direction
    const double up = rn::adapt_exposure(4, 14, 0.4, 0.4, 1.5), down = rn::adapt_exposure(14, 4, 1.5, 0.4, 1.5);
    JAGE_CHECK(std::fabs(up - (14 - 10 * std::exp(-1.0))) < 1e-9 && std::fabs(down - (4 + 10 * std::exp(-1.0))) < 1e-9);
    // frame-rate independent: 30 steps of 1/30 s land where one step of 1 s does
    double ev = 4;
    for (int i = 0; i < 30; ++i) ev = rn::adapt_exposure(ev, 14, 1.0 / 30, 0.4, 1.5);
    JAGE_CHECK(std::fabs(ev - rn::adapt_exposure(4, 14, 1.0, 0.4, 1.5)) < 1e-9);
    JAGE_CHECK(rn::adapt_exposure(7, 9, 0, 0.4, 1.5) == 7 && rn::adapt_exposure(7, 9, 0.1, 0, 0) == 9);
}

JAGE_TEST(exposure, exposure_volumes_blend_and_the_settings_have_their_profile_keys) {
    rn::link_renderer_components();
    rn::PostSettings stack;
    rn::VolumeProfile cave;
    cave.settings.exposure.min_ev100 = {-4, true};
    cave.settings.exposure.compensation = {-1, true};
    rn::blend_profile(stack, cave, 0.5f);
    JAGE_CHECK(stack.exposure.min_ev100.value == -3.0f && stack.exposure.compensation.value == -0.5f && stack.exposure.max_ev100.value == 17.0f);
    rn::VolumeProfile back;
    std::string error;
    JAGE_CHECK(back.from_json(cave.to_json(), error) && back.settings.exposure.min_ev100.override && back.settings.exposure.min_ev100.value == -4.0f && !back.settings.exposure.max_ev100.override);
    rn::RenderSettings s;
    JAGE_CHECK(s.auto_exposure && s.exposure_metering_stride == 2 && s.display_transform == rn::TonemappingMode::Neutral && s.grading_hdr);
    std::vector<std::string> issues;
    js::Value j;
    js::ParseError e;
    JAGE_CHECK(js::parse("{\"auto_exposure\": false, \"exposure_metering_stride\": 3, \"display_transform\": \"agx\"}", j, e));
    rn::render_settings_from_json(j, s, issues);
    JAGE_CHECK(issues.empty() && !s.auto_exposure && s.exposure_metering_stride == 3 && s.display_transform == rn::TonemappingMode::AgX);
    rn::RenderSettings round;
    rn::render_settings_from_json(rn::render_settings_to_json(s), round, issues);
    JAGE_CHECK(issues.empty() && !round.auto_exposure && round.exposure_metering_stride == 3 && round.display_transform == rn::TonemappingMode::AgX);
    rn::RenderSettings low = rn::test_scene_settings("low");
    JAGE_CHECK(low.exposure_metering_stride == 4 && low.auto_exposure);
}

// The light units on the GPU: a white Lambertian floor under 100000 lux, and under an 800 lm lamp 2 m above it, against the photometric formula.
JAGE_TEST(exposuregpu, a_floor_under_lux_and_lumen_renders_its_photometric_luminance) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    if (!jage::test::require_graphics_device(dev, "auto exposure")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const std::uint32_t plane = renderer.meshes().add_primitive("units/plane", rn::make_plane(40, 1));
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f; m.smoothness = 0; m.flags = rn::kSpecularHighlightsOff | rn::kEnvironmentReflectionsOff;
    const std::uint32_t mat = renderer.materials().add("units/white", m, "Lit", false, false);
    const jage::ecs::Entity floor = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(floor)->mesh.id = 77001; world.get<rn::MeshRenderer>(floor)->material.id = 77002;
    renderer.bind_mesh(77001, plane); renderer.bind_material(77002, mat);
    const jage::ecs::Entity env = world.create<rn::Environment>();
    rn::Environment* en = world.get<rn::Environment>(env);
    en->ambient_mode = rn::AmbientMode::Flat; en->ambient_sky_color = {0, 0, 0, 1}; en->reflection_intensity = 0;
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0, 4, 0};
    world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->fov = 20; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor;
    const jage::ecs::Entity light = world.create<jage::scene::Transform, rn::Light>();
    rn::Light* l = world.get<rn::Light>(light);
    l->kind = rn::LightKind::Directional; l->intensity = 100000; l->shadows = false;
    world.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false;
    std::vector<float> px;
    auto centre = [&]() { const std::size_t i = (32u * 64u + 32u) * 4u; return static_cast<double>(px[i + 1]); };
    JAGE_CHECK(renderer.render_to_float(world, s, px, error));
    const double sun_expected = 0.5 * 0.96 * 100000.0 / kPi / rn::max_luminance(15);
    std::printf("    100000 lux on albedo 0.5 at EV100 15: %.5f, expected %.5f\n", centre(), sun_expected);
    JAGE_CHECK(std::fabs(centre() / sun_expected - 1.0) < 0.015);
    // an 800 lm point light 2 m above the floor at EV100 2: 15.9 lux, 2.53 cd/m2
    l->kind = rn::LightKind::Point; l->unit = rn::LightUnit::Lumen; l->intensity = 800; l->range = 50;
    world.get<jage::scene::Transform>(light)->position = {0, 2, 0};
    c->ev100 = 2;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_float(world, s, px, error));
    const double lamp_expected = 0.5 * 0.96 * (800.0 / (4 * kPi) / 4.0) / kPi / rn::max_luminance(2) * std::pow(std::clamp(1.0 - std::pow(4.0 / 2500.0, 2.0), 0.0, 1.0), 2.0);
    std::printf("    800 lm at 2 m on albedo 0.5 at EV100 2: %.5f, expected %.5f\n", centre(), lamp_expected);
    JAGE_CHECK(std::fabs(centre() / lamp_expected - 1.0) < 0.015);
    JAGE_CHECK(renderer.stats().exposure_ev100 == 2.0f && !renderer.stats().exposure_histogram);
}

JAGE_TEST(exposure, display_requests_follow_the_surface_and_keep_project_white) {
    using Mode = jage::rhi::OutputMode;
    rn::RenderSettings settings;
    JAGE_CHECK(settings.output_mode == Mode::SDR && settings.paper_white == 203.0f);
    js::Value j;
    js::ParseError error;
    std::vector<std::string> issues;
    JAGE_CHECK(js::parse(R"({"output_mode":"hdr10","paper_white":180})", j, error));
    rn::render_settings_from_json(j, settings, issues);
    rn::RenderSettings saved;
    rn::render_settings_from_json(rn::render_settings_to_json(settings), saved, issues);
    JAGE_CHECK(issues.empty() && saved.output_mode == Mode::HDR10 && saved.paper_white == 180.0f);
    jage::rhi::DisplayCaps display;
    JAGE_CHECK(display.choose(saved.output_mode) == Mode::SDR);
    display.hdr10 = true;
    JAGE_CHECK(display.choose(saved.output_mode) == Mode::HDR10);
    display = {};
    display.scrgb = true;
    JAGE_CHECK(display.choose(saved.output_mode) == Mode::SDR);
    JAGE_CHECK(display.choose(Mode::ScRGB) == Mode::ScRGB);
    JAGE_CHECK(display.choose(Mode::SDR) == Mode::SDR);
}

JAGE_TEST(exposuregpu, display_ramp_encodes_black_paper_white_and_highlights_offscreen) {
    namespace r = jage::rhi;
    namespace rg = jage::rendergraph;
    auto dev = jage::test::try_create_native_device("display-ramp", true);
    if (!jage::test::require_graphics_device(dev, "display ramp")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    constexpr float ramp[][4] = {{0, 0, 0, 1}, {0.25f, 0.25f, 0.25f, 1}, {1, 1, 1, 1}, {4, 4, 4, 1},
                                 {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {10000, 10000, 10000, 1}};
    r::TextureDesc td;
    td.width = 8;
    td.height = 1;
    td.format = r::Format::RGBA32Float;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    const auto source = dev->create_texture(td, {reinterpret_cast<const std::uint8_t*>(ramp), sizeof ramp});
    JAGE_CHECK(source.valid());
    if (!source.valid()) return;
    const auto pitch = r::texture_copy_pitch(64);
    r::BufferDesc rb;
    rb.size = pitch;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    const auto readback = dev->create_buffer(rb);
    auto* present = renderer.fullscreen_program("present.slang", "fsPresent", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    JAGE_CHECK(present != nullptr);
    for (const bool pq : {false, true}) {
        td.format = pq ? r::Format::RGB10A2Unorm : r::Format::RGBA16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        auto* program = renderer.fullscreen_program("present.slang", "fsDisplay", td.format, 1, rn::Renderer::Blend::None, error);
        JAGE_CHECK(program != nullptr);
        if (program == nullptr || present == nullptr) break;
        const auto target = dev->create_texture(td);
        rg::Graph graph(*dev);
        dev->begin_frame();
        graph.begin();
        const auto input = graph.import_texture(source, r::ResourceState::ShaderRead, "display-ramp");
        const auto out = graph.import_texture(target, r::ResourceState::Common, "display-code");
        auto intermediate = td;
        intermediate.format = r::Format::RGBA16Float;
        intermediate.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        const auto signal = graph.create_texture(intermediate);
        renderer.add_fullscreen_pass(graph, "present", present, {input}, signal, 8, 1,
            [](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
                const std::uint32_t p[] = {idx[0], sampler, std::bit_cast<std::uint32_t>(-8.0f), std::bit_cast<std::uint32_t>(1.0f)};
                std::memcpy(push, p, sizeof p);
                return sizeof p;
            });
        renderer.add_fullscreen_pass(graph, "display", program, {signal}, out, 8, 1,
            [pq](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* push) {
                const std::uint32_t p[] = {idx[0], sampler, (4096u << 3) | (pq ? 4u : 0u), std::bit_cast<std::uint32_t>(200.0f)};
                std::memcpy(push, p, sizeof p);
                return sizeof p;
            });
        graph.export_resource(out, r::ResourceState::CopySource);
        const bool ok = graph.compile();
        JAGE_CHECK(ok);
        if (ok) graph.execute();
        dev->end_frame();
        dev->wait_idle();
        if (ok) {
            auto* cl = dev->create_command_list(r::QueueType::Graphics, "display readback");
            cl->begin();
            cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, pitch);
            cl->end();
            r::CommandList* lists[] = {cl};
            dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
            dev->destroy_command_list(cl);
            const auto* bytes = static_cast<const std::uint8_t*>(dev->map(readback));
            JAGE_CHECK(bytes != nullptr);
            if (bytes != nullptr) {
                constexpr int codes[][3] = {{0, 0, 0}, {450, 450, 450}, {592, 592, 592}, {744, 744, 744},
                                            {543, 333, 224}, {478, 584, 354}, {295, 200, 581}, {744, 744, 744}};
                constexpr int halves[] = {0, 0x3900, 0x4100, 0x4900, 0x4100, 0x4100, 0x4100, 0x4900};
                for (unsigned i = 0; i < 8; ++i) {
                    for (unsigned c = 0; c < 3; ++c) {
                        if (pq) {
                            std::uint32_t pixel = 0;
                            std::memcpy(&pixel, bytes + 4 * i, 4);
                            JAGE_CHECK(std::abs(static_cast<int>((pixel >> (10 * c)) & 1023u) - codes[i][c]) <= 2);
                        } else {
                            std::uint16_t channel = 0;
                            std::memcpy(&channel, bytes + 8 * i + 2 * c, 2);
                            JAGE_CHECK(std::abs(static_cast<int>(channel) - (ramp[i][c] == 0 ? 0 : halves[i])) <= 3);
                        }
                    }
                }
                dev->unmap(readback);
            }
        }
        graph.release();
        dev->destroy(target);
    }
    dev->destroy(readback);
    dev->destroy(source);
}

// Neutral keeps base colours plus the dielectric 0.04 up to 0.76 and, with AgX, clips no channel at 16 times the exposure; None clips.
JAGE_TEST(exposuregpu, the_display_transforms_keep_midtones_and_never_clip_a_channel) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    if (!jage::test::require_graphics_device(dev, "auto exposure")) return;
    Jobs jobs;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    jage::ecs::World world;
    const std::uint32_t quad = renderer.meshes().add_primitive("dt/quad", rn::make_plane(1, 1));
    const float colours[6][3] = {{0.84f, 0.12f, 0.12f}, {0.12f, 0.70f, 0.20f}, {0.15f, 0.25f, 0.80f}, {0.80f, 0.76f, 0.12f}, {0.50f, 0.50f, 0.50f}, {0.30f, 0.20f, 0.12f}};
    for (int i = 0; i < 6; ++i) {
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = colours[i][0]; m.base_color[1] = colours[i][1]; m.base_color[2] = colours[i][2]; m.flags = rn::kUnlit;
        const std::uint32_t mat = renderer.materials().add("dt/" + std::to_string(i), m, "Unlit", false, false);
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(e)->position = {-2.5f + static_cast<float>(i), 0, 0};
        world.get<rn::MeshRenderer>(e)->mesh.id = 78000 + static_cast<std::uint64_t>(i) * 2; world.get<rn::MeshRenderer>(e)->material.id = 78001 + static_cast<std::uint64_t>(i) * 2;
        renderer.bind_mesh(78000 + static_cast<std::uint64_t>(i) * 2, quad); renderer.bind_material(78001 + static_cast<std::uint64_t>(i) * 2, mat);
    }
    const jage::ecs::Entity cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0, 6, 0};
    world.get<jage::scene::Transform>(cam)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->orthographic = true; c->ortho_size = 0.5f; c->aspect = 6; c->msaa = 1; c->post_processing = true; c->clear_flags = rn::CameraClearFlags::SolidColor;
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 192; s.height = 32; s.msaa = 1;
    std::vector<float> px;
    auto sample = [&](int i, int ch) { const std::size_t at = (16u * 192u + static_cast<std::size_t>(16 + 32 * i)) * 4u; return static_cast<double>(px[at + static_cast<std::size_t>(ch)]); };
    for (const bool hdr : {false, true}) {
        s.grading_hdr = hdr;
        s.display_transform = rn::TonemappingMode::Neutral;
        c->exposure_compensation = 0;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, px, error));
        double worst = 0;
        for (int i = 0; i < 6; ++i) for (int ch = 0; ch < 3; ++ch) {
            const double in = static_cast<double>(colours[i][ch]);
            if (std::min({colours[i][0], colours[i][1], colours[i][2]}) >= 0.08f && std::max({colours[i][0], colours[i][1], colours[i][2]}) <= 0.8f) worst = std::max(worst, std::fabs(sample(i, ch) - (in - 0.04)));
        }
        std::printf("    neutral, grading %s: largest deviation from the base colour less 0.04 %.4f\n", hdr ? "hdr" : "ldr", worst);
        JAGE_CHECK(worst < (hdr ? 0.012 : 0.006));
        for (const rn::TonemappingMode mode : {rn::TonemappingMode::Neutral, rn::TonemappingMode::AgX, rn::TonemappingMode::None}) {
            s.display_transform = mode;
            c->exposure_compensation = 4;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_float(world, s, px, error));
            int clipped = 0, order_kept = 0;
            for (int i = 0; i < 6; ++i) {
                for (int ch = 0; ch < 3; ++ch) clipped += sample(i, ch) >= (mode == rn::TonemappingMode::None ? 0.99 : 0.999) ? 1 : 0;  // None: within the LDR LUT's last step
                const bool r_top = colours[i][0] > colours[i][1] && colours[i][0] > colours[i][2];  // grey has no top channel
                order_kept += !r_top || (sample(i, 0) >= sample(i, 1) && sample(i, 0) >= sample(i, 2)) ? 1 : 0;
            }
            std::printf("    16x over, %s, grading %s: %d of 18 channels at 1, red stays the top channel in %d of 6\n", std::string(rn::display_transform_name(mode)).c_str(), hdr ? "hdr" : "ldr", clipped, order_kept);
            if (mode == rn::TonemappingMode::None) JAGE_CHECK(clipped >= 9);
            else JAGE_CHECK(clipped == 0 && order_kept == 6);
        }
        const auto baseline = px;
        s.output_headroom = 4;
        for (const auto mode : {rn::TonemappingMode::Neutral, rn::TonemappingMode::AgX, rn::TonemappingMode::ACES,
                                rn::TonemappingMode::Filmic, rn::TonemappingMode::None}) {
            s.display_transform = mode;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_float(world, s, px, error));
            if (px.empty()) return;
            const double grey = sample(4, 0);
            constexpr double expected[2][5] = {{3.0996, 3.0742, 2.9863, 3.0996, 2.7852},
                                               {3.0996, 3.0742, 2.9844, 3.0996, 2.7852}};
            JAGE_CHECK(std::abs(grey - expected[hdr ? 1 : 0][static_cast<unsigned>(mode)]) < 0.012);
            std::printf("    %s grey at four stops: %.6f paper whites\n", std::string(rn::display_transform_name(mode)).c_str(), grey);
        }
        s.output_headroom = 1;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, px, error) && px == baseline);
    }
}

// The acceptance walk: from the lamp-lit room out into the sun and back, auto exposure against its time constants, limits and clipping.
JAGE_TEST(exposuregpu, the_walk_from_the_dark_room_into_the_sun_adapts_in_its_time_constants) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    if (!jage::test::require_graphics_device(dev, "auto exposure")) return;
    Jobs jobs;
    rn::ExposureWalkOptions o;
    o.settings = rn::test_scene_settings();
    o.settings.width = 320; o.settings.height = 180;
    o.fps = 30;
    rn::ExposureWalk walk;
    std::string error;
    JAGE_CHECK(rn::run_exposure_walk(*dev, o, walk, error));
    if (walk.frames.size() < 400) return;
    const rn::Exposure defaults;
    // inside facing the door, the camera still: one metering snaps, then the EV100 stands
    const Segment still = segment(walk, 0.5, 3.0);
    double drift = 0;
    for (std::size_t i = still.first + 1; i <= still.last; ++i) drift = std::max(drift, std::fabs(static_cast<double>(walk.frames[i].ev100 - walk.frames[i - 1].ev100)));
    // outside, the camera still: towards the brighter target with adapt_brighter; back inside with adapt_darker
    const Segment out = segment(walk, 5.0 + 4.0 / 30, 9.0), in = segment(walk, 12.0 + 4.0 / 30, 16.0);
    const double up = adaptation_error(walk, out, static_cast<double>(defaults.adapt_brighter.value)), down = adaptation_error(walk, in, static_cast<double>(defaults.adapt_darker.value));
    const rn::ExposureWalkFrame& room = walk.frames[still.last];
    const rn::ExposureWalkFrame& sun = walk.frames[out.last];
    const rn::ExposureWalkFrame& back = walk.frames[in.last];
    std::printf("    latency %u frames; room EV100 %.3f (drift %.5f), outside %.3f (target %.3f), back inside %.3f (target %.3f)\n", room.latency, static_cast<double>(room.ev100), drift,
                static_cast<double>(sun.ev100), static_cast<double>(sun.target_ev100), static_cast<double>(back.ev100), static_cast<double>(back.target_ev100));
    std::printf("    largest distance from the exponential: brighter %.4f EV, darker %.4f EV\n", up, down);
    std::printf("    clipped: room %.4f, outside %.4f, back inside %.4f; mean display luminance: room %.4f, back inside %.4f\n", room.clipped, sun.clipped, back.clipped, room.mean_display, back.mean_display);
    JAGE_CHECK(drift <= 0.01);
    JAGE_CHECK(up <= 0.1 && down <= 0.1);
    // the mean has no percentile window: the door's dark frame and the blocks' shadows weigh on the sunlit view
    const bool mean = !(dev->capabilities().compute && dev->capabilities().compute_buffers);
    bool form = false;
    for (const rn::ExposureWalkFrame& f : walk.frames) { form = form || (mean ? f.mean : f.histogram); JAGE_CHECK(!(mean ? f.histogram : f.mean)); }
    std::printf("    metering: %s\n", mean ? "fragment mean" : "histogram");
    JAGE_CHECK(form && sun.ev100 > (mean ? 11.5f : 13.0f) && sun.ev100 < (mean ? 15.0f : 16.5f) && room.ev100 < sun.ev100 - 6.0f);
    JAGE_CHECK(std::fabs(sun.ev100 - sun.target_ev100) < 0.1f && std::fabs(back.ev100 - back.target_ev100) < 0.5f);
    JAGE_CHECK(room.clipped <= 0.15 && sun.clipped <= 0.02 && back.clipped <= 0.05);
    JAGE_CHECK(room.mean_display >= 0.05 && room.mean_display <= 0.30 && back.mean_display >= 0.05 && back.mean_display <= 0.30);
    // a compute device walks the mean's form too, out into the sun at 10 frames a second, inside the bounds a device without compute buffers is held to
    if (!mean) {
        rn::ExposureWalkOptions m = o;
        m.settings.exposure_metering = rn::ExposureMeteringMode::Mean;
        m.fps = 10;
        m.frames = 90;
        rn::ExposureWalk by_mean;
        JAGE_CHECK(rn::run_exposure_walk(*dev, m, by_mean, error));
        if (by_mean.frames.size() < 90) return;
        const rn::ExposureWalkFrame& mean_room = by_mean.frames[segment(by_mean, 0.5, 3.0).last];
        const rn::ExposureWalkFrame& mean_sun = by_mean.frames.back();
        bool metered = false;
        for (const rn::ExposureWalkFrame& f : by_mean.frames) { metered = metered || f.mean; JAGE_CHECK(!f.histogram); }
        std::printf("    by the mean: room EV100 %.3f, outside %.3f (target %.3f)\n", static_cast<double>(mean_room.ev100), static_cast<double>(mean_sun.ev100), static_cast<double>(mean_sun.target_ev100));
        JAGE_CHECK(metered && mean_sun.ev100 > 11.5f && mean_sun.ev100 < 15.0f && mean_room.ev100 < mean_sun.ev100 - 6.0f && std::fabs(mean_sun.ev100 - mean_sun.target_ev100) < 0.1f);
    }
    // the forest: alpha-tested cards over sunlit ground, the camera panning; after adaptation nothing clips and the midtones hold
    o.kind = rn::ExposureSceneKind::Forest;
    rn::ExposureWalk forest;
    JAGE_CHECK(rn::run_exposure_walk(*dev, o, forest, error));
    double forest_clipped = 0, forest_low = 1, forest_high = 0;
    for (const rn::ExposureWalkFrame& f : forest.frames) {
        if (f.seconds < 1.0) continue;
        forest_clipped = std::max(forest_clipped, f.clipped);
        forest_low = std::min(forest_low, f.mean_display); forest_high = std::max(forest_high, f.mean_display);
    }
    std::printf("    forest: EV100 %.3f, clipped at most %.4f, mean display luminance %.4f to %.4f\n", static_cast<double>(forest.frames.back().ev100), forest_clipped, forest_low, forest_high);
    JAGE_CHECK(forest_clipped <= 0.01 && forest_low >= 0.05 && forest_high <= 0.30 && forest.frames.back().ev100 > 13.0f);
    o.kind = rn::ExposureSceneKind::Interior;
    // the off form: the camera's own EV100 every frame, no histogram
    o.settings.auto_exposure = false;
    o.frames = 60;
    rn::ExposureWalk fixed;
    JAGE_CHECK(rn::run_exposure_walk(*dev, o, fixed, error));
    bool steady = true;
    for (const rn::ExposureWalkFrame& f : fixed.frames) steady = steady && f.ev100 == 15.0f && !f.histogram && !f.mean && f.passes == 0;
    JAGE_CHECK(steady);
}

// With auto exposure off the frame records no exposure pass; with it three (clear, histogram, readback) or the mean's chain; a moonlit night stays dark.
JAGE_TEST(exposuregpu, auto_exposure_off_records_no_pass_and_a_dark_room_stays_dark) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    if (!jage::test::require_graphics_device(dev, "auto exposure")) return;
    Jobs jobs;
    rn::ExposureWalkOptions o;
    o.settings = rn::test_scene_settings();
    o.timing = true;
    o.frames = 8;
    rn::ExposureWalk on, off;
    std::string error;
    JAGE_CHECK(rn::run_exposure_walk(*dev, o, on, error));
    o.settings.auto_exposure = false;
    JAGE_CHECK(rn::run_exposure_walk(*dev, o, off, error));
    std::uint32_t on_passes = 0, off_passes = 0;
    for (const rn::ExposureWalkFrame& f : on.frames) on_passes = std::max(on_passes, f.passes);
    for (const rn::ExposureWalkFrame& f : off.frames) off_passes = std::max(off_passes, f.passes);
    // the histogram's three, or the mean's reduction chain where compute writes no buffer
    const bool by_mean = !(dev->capabilities().compute && dev->capabilities().compute_buffers);
    const std::uint32_t expected = by_mean ? rn::exposure_mean_passes(o.settings.width, o.settings.height, o.settings.exposure_metering_stride) : 3u;
    bool form = false;
    for (const rn::ExposureWalkFrame& f : on.frames) { form = form || (by_mean ? f.mean : f.histogram); JAGE_CHECK(!(by_mean ? f.histogram : f.mean)); }
    std::printf("    exposure passes per frame: on %u (%s, %u expected), off %u\n", on_passes, by_mean ? "mean" : "histogram", expected, off_passes);
    JAGE_CHECK(form && on_passes == expected && off_passes == 0);
    // by the mean at a render scale the walk counts the chain of the scaled frame, as the frame's own graph does
    rn::ExposureWalkOptions scaled = o;
    scaled.settings.auto_exposure = true;
    scaled.settings.exposure_metering = rn::ExposureMeteringMode::Mean;
    scaled.settings.render_scale = 0.75f;
    scaled.settings.exposure_metering_stride = 4;
    scaled.frames = 4;
    rn::ExposureWalk timed, counted;
    JAGE_CHECK(rn::run_exposure_walk(*dev, scaled, timed, error));
    scaled.timing = false;
    JAGE_CHECK(rn::run_exposure_walk(*dev, scaled, counted, error));
    std::uint32_t timed_passes = 0, counted_passes = 0;
    for (const rn::ExposureWalkFrame& f : timed.frames) timed_passes = std::max(timed_passes, f.passes);
    for (const rn::ExposureWalkFrame& f : counted.frames) counted_passes = std::max(counted_passes, f.passes);
    std::printf("    by the mean at render scale 0.75, stride 4: %u passes in the graph, %u counted by the walk\n", timed_passes, counted_passes);
    JAGE_CHECK(timed_passes > 0 && timed_passes == counted_passes);
    // the lamps off under a full moon's 0.25 lux: the EV100 rests at the volume's lower limit and the night stays dark
    rn::Renderer renderer(*dev);
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::ExposureScene scene;
    JAGE_CHECK(rn::build_exposure_scene(renderer, world, rn::ExposureSceneKind::Interior, scene, error));
    for (const jage::ecs::Entity e : scene.lamps) world.get<rn::Light>(e)->intensity = 0;
    world.get<rn::Light>(scene.sun)->intensity = 0.25f;
    world.get<rn::Environment>(scene.environment)->ambient_sky_color = {0, 0, 0, 1};
    rn::place_exposure_camera(world, scene, 7.0);
    world.advance_tick();
    rn::RenderSettings s = rn::test_scene_settings();
    std::vector<float> px;
    for (int f = 0; f < 6; ++f) { s.time_seconds = f / 30.0; JAGE_CHECK(renderer.render_to_float(world, s, px, error)); }
    double sum = 0;
    for (std::size_t i = 0; i < px.size(); i += 4) sum += 0.2126 * static_cast<double>(px[i]) + 0.7152 * static_cast<double>(px[i + 1]) + 0.0722 * static_cast<double>(px[i + 2]);
    const double mean = sum / static_cast<double>(px.size() / 4);
    std::printf("    moonlight: EV100 %.3f (limit %.1f), mean display luminance %.5f\n", static_cast<double>(renderer.stats().exposure_ev100), static_cast<double>(rn::Exposure{}.min_ev100.value), mean);
    JAGE_CHECK(renderer.stats().exposure_ev100 == rn::Exposure{}.min_ev100.value && mean < 0.03);
}

// The probe `renderer/exposure-walk` passes on the form its device meters by, the histogram or the mean.
JAGE_TEST(exposuregpu, the_walk_probe_passes_on_the_form_its_device_meters_by) {
    if (!jage::test::require_native_backend("auto exposure")) return;
    const jage::core::Probe* probe = nullptr;
    for (const jage::core::Probe& p : jage::core::probes()) if (p.name == "exposure-walk") probe = &p;
    JAGE_CHECK(probe != nullptr);
    if (probe == nullptr) return;
    JAGE_CHECK(jage::core::run_probe(*probe).ok);
}

// Every old value migrates in range: a scene from before step 5 keeps its image, edge values included, nothing falls back to a default.
JAGE_TEST(exposure, version_1_values_at_the_edges_of_their_ranges_migrate_and_keep_their_image) {
    rn::link_renderer_components();
    // the test game's sun as committed before step 5 (version 1, intensity 1.6)
    std::string text;
    JAGE_CHECK(jage::platform::read_text(std::string(JAGE_RENDERER_FIXTURES) + "/../../../../tests/testgame/project/scenes/Main/objects/aaaaac.json", text));
    js::Value doc;
    js::ParseError e;
    JAGE_CHECK(js::parse(text, doc, e) && doc.find("components") != nullptr && doc.find("components")->find("Light") != nullptr);
    rn::Light sun;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::from_json(*sc::find_type("Light"), *doc.find("components")->find("Light"), &sun, issues) && issues.empty());
    std::printf("    the test game's sun: intensity %.1f lux, shader value %.7f\n", static_cast<double>(sun.intensity), static_cast<double>(rn::light_shader_intensity(sun)));
    JAGE_CHECK(std::fabs(rn::light_shader_intensity(sun) / 1.6f - 1.0f) < 2e-7f);
    // version 1's largest light intensity (100000) and the camera's whole exposure range (0 to 100)
    rn::Light brightest;
    JAGE_CHECK(read_component("Light", "{\"kind\": \"Point\", \"intensity\": 100000}", brightest) && std::fabs(rn::light_shader_intensity(brightest) / 100000.0f - 1.0f) < 2e-7f);
    for (const double k : {100.0, 2.0, 0.01, 0.001, 0.0}) {
        rn::Camera c;
        const std::string json = "{\"exposure\": " + std::to_string(k) + "}";
        const bool read = read_component("Camera", json.c_str(), c);
        const double scale = rn::pre_exposure(static_cast<double>(c.ev100));
        std::printf("    exposure %g: read %d, EV100 %.4f, scale %.7g\n", k, read ? 1 : 0, static_cast<double>(c.ev100), scale);
        JAGE_CHECK(read && c.exposure_mode == rn::ExposureMode::Fixed);
        // the factor itself, or below 2^-20 (an image black in every channel) where it was 0
        JAGE_CHECK(k > 0 ? std::fabs(scale / k - 1.0) < 1e-5 : scale <= std::ldexp(1.0, -20));
    }
}

// A prefab instance saved before step 5 (scene format 1) overrides its lamp's intensity and its camera's exposure in the old units: both migrate.
JAGE_TEST(exposure, prefab_overrides_of_format_1_migrate_with_their_components) {
    rn::link_renderer_components();
    namespace scn = jage::scene;
    namespace pf = jage::platform;
    const jage::test::TempDir root_tmp_1("overrides", false);
    const std::string& root = root_tmp_1.path();
    const char* head = "{\"format\": \"jage-scene\", \"version\": 1, ";
    JAGE_CHECK(pf::create_directories(pf::join(root, "prefabs/lamp/objects")) && pf::create_directories(pf::join(root, "scene/objects")));
    JAGE_CHECK(pf::write_text(pf::join(root, "prefabs/lamp/scene.json"), std::string(head) + "\"name\": \"lamp\", \"kind\": \"prefab\", \"objects\": [\"aaaaab\"], \"next_id\": 3}"));
    JAGE_CHECK(pf::write_text(pf::join(root, "prefabs/lamp/objects/aaaaab.json"), R"({"id": "aaaaab", "stable": "5e1ea5e000000a01", "name": "Lamp", "components": {"Light": {"kind": "Point", "intensity": 2.0}, "Camera": {"exposure": 1.0}}})"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scene/scene.json"), std::string(head) + "\"name\": \"old\", \"kind\": \"scene\", \"objects\": [\"aaaaab\"], \"next_id\": 3}"));
    JAGE_CHECK(pf::write_text(pf::join(root, "scene/objects/aaaaab.json"), R"({"id": "aaaaab", "stable": "5e1ea5e000000a02", "name": "LampA", "components": {}, "prefab": {"path": "prefabs/lamp", "overrides": {"Light/intensity": 7, "Camera/exposure": 0.5}}})"));
    scn::Document prefab, scene, out;
    std::vector<scn::Issue> issues;
    JAGE_CHECK(prefab.load(pf::join(root, "prefabs/lamp"), issues) && scene.load(pf::join(root, "scene"), issues));
    const scn::PrefabLoader loader = [&](std::string_view path) -> const scn::Document* { return path == "prefabs/lamp" ? &prefab : nullptr; };
    JAGE_CHECK(scn::expand_prefabs(scene, loader, out, issues));
    for (const scn::Issue& i : issues) std::printf("    issue: %s\n", i.text().c_str());
    const scn::Entity* e = out.roots().empty() ? nullptr : out.find(out.roots()[0]);
    JAGE_CHECK(e != nullptr && e->components.contains("Light") && e->components.contains("Camera"));
    if (e == nullptr || !e->components.contains("Light") || !e->components.contains("Camera")) return;
    const js::Value& light = e->components.at("Light");
    const js::Value& camera = e->components.at("Camera");
    const double lux = light.find("intensity") != nullptr ? light.find("intensity")->as_double() : 0.0;
    const std::string mode = camera.find("exposure_mode") != nullptr ? camera.find("exposure_mode")->as_string() : std::string();
    const double ev = camera.find("ev100") != nullptr ? camera.find("ev100")->as_double() : 0.0;
    std::printf("    the override of 7: %.1f lux (%.6f of the reference); the override of exposure 0.5: %s EV100 %.4f\n", lux, lux / rn::kReferenceIlluminance, mode.c_str(), ev);
    JAGE_CHECK(issues.empty() && std::fabs(lux / rn::kReferenceIlluminance / 7.0 - 1.0) < 1e-9 && mode == "Fixed" && std::fabs(ev - 16.0) < 1e-9);
    (void)pf::remove_directory(root);
}

// The census asks the forms a setting can select: an exposure volume's sky weight makes the forward fragments write depth.
JAGE_TEST(exposuregpu, the_census_asks_the_depth_forms_an_exposure_volumes_sky_weight_selects) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.09f);
    (void)f.volume("{\"Exposure\": {\"skyWeight\": {\"value\": 0.25, \"override\": true}}}", 82001);
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir census_log_tmp_2("exposure-census");
    const std::string census_log = census_log_tmp_2.child("file.txt");
    const jage::test::TempDir play_log_tmp_3("exposure-play");
    const std::string play_log = play_log_tmp_3.child("file.txt");
    sh::set_request_log(census_log);
    (void)f.renderer->census(f.s, rn::ShaderCensus{});
    sh::set_request_log(play_log);
    for (int i = 0; i < 2; ++i) JAGE_CHECK(f.frame(i));
    sh::set_request_log("");
    std::string asked, played;
    JAGE_CHECK(p::read_text(census_log, asked) && p::read_text(play_log, played));
    (void)p::remove_file(census_log);
    (void)p::remove_file(play_log);
    // a request is its key, the first field; the line also names where it was asked from
    std::set<std::string> census_keys;
    std::istringstream a(asked), b(played);
    for (std::string line; std::getline(a, line);) census_keys.insert(line.substr(0, line.find('\t')));
    std::uint32_t missed = 0;
    for (std::string line; std::getline(b, line);) if (line.find("JAGE_FORWARD_MOTION") != std::string::npos && !census_keys.contains(line.substr(0, line.find('\t')))) { ++missed; std::printf("    played, not asked: %s\n", line.c_str()); }
    JAGE_CHECK(missed == 0);
}

// A value no volume should hold never reaches the adaptation, and an EV100 that went wrong recovers by itself.
JAGE_TEST(exposuregpu, an_exposure_volume_out_of_range_never_poisons_the_adaptation) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.09f);
    const double target = grey_ev100(0.09);
    int frame = 0;
    for (; frame < 12; ++frame) JAGE_CHECK(f.frame(frame));
    const jage::ecs::Entity bad = f.volume("{\"Exposure\": {\"compensation\": {\"value\": 1e100, \"override\": true}, \"adaptDarker\": {\"value\": -3, \"override\": true}, \"lowPercent\": {\"value\": 1e300, \"override\": true}}}", 82002);
    bool finite = true;
    for (const int end = frame + 12; frame < end; ++frame) { JAGE_CHECK(f.frame(frame)); finite = finite && std::isfinite(f.ev()) && std::isfinite(f.centre()); }
    f.world.destroy(bad);
    f.world.advance_tick();
    f.camera().exposure_compensation = std::numeric_limits<float>::quiet_NaN();
    f.world.advance_tick();
    for (const int end = frame + 6; frame < end; ++frame) { JAGE_CHECK(f.frame(frame)); finite = finite && std::isfinite(f.ev()) && std::isfinite(f.centre()); }
    f.camera().exposure_compensation = 0;
    f.world.advance_tick();
    for (const int end = frame + 90; frame < end; ++frame) JAGE_CHECK(f.frame(frame));
    std::printf("    finite throughout %d; three seconds after: EV100 %.4f (target %.4f), centre %.4f\n", finite ? 1 : 0, f.ev(), target, f.centre());
    JAGE_CHECK(finite && std::fabs(f.ev() - target) < 0.05 && std::fabs(f.centre() - 0.18) < 0.01);
}

// A still meters the scene it captures: its frames include the first histogram's readback, and a second still repeats it bit for bit.
JAGE_TEST(exposuregpu, a_still_of_an_auto_camera_is_metered_and_repeats) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.009f);
    auto still = [&](std::vector<float>& out) {
        bool ok = f.frame(0);
        for (std::uint32_t i = 1; i < f.renderer->still_frames(); ++i) ok = ok && f.frame(0);
        out = f.px;
        return ok;
    };
    std::vector<float> first, second;
    JAGE_CHECK(still(first));
    const std::uint32_t frames = f.renderer->still_frames();
    const double ev = f.ev();
    JAGE_CHECK(still(second));
    std::printf("    still of %u frames: EV100 %.4f (target %.4f), centre %.4f, repeat %d\n", frames, ev, grey_ev100(0.009), static_cast<double>(first[(32u * 64u + 32u) * 4u + 1u]), first == second ? 1 : 0);
    JAGE_CHECK(std::fabs(ev - grey_ev100(0.009)) < 0.05 && std::fabs(static_cast<double>(first[(32u * 64u + 32u) * 4u + 1u]) - 0.18) < 0.01 && first == second);
}

// The frame camera resolves its metering before any camera of the frame renders: a second screen camera shows the same EV100 every frame.
JAGE_TEST(exposuregpu, a_second_screen_camera_renders_at_the_frames_exposure_while_it_adapts) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.09f);
    const jage::ecs::Entity bright = f.unlit(0.36f, -1);
    f.camera().viewport = {0.5f, 0, 0.5f, 1};
    f.camera().priority = 1;
    const jage::ecs::Entity left = f.world.create<jage::scene::Transform, rn::Camera>();
    *f.world.get<jage::scene::Transform>(left) = *f.world.get<jage::scene::Transform>(f.cam);
    *f.world.get<rn::Camera>(left) = f.camera();
    f.world.get<rn::Camera>(left)->viewport = {0, 0, 0.5f, 1};
    f.world.get<rn::Camera>(left)->priority = 0;
    f.world.advance_tick();
    int frame = 0;
    for (; frame < 12; ++frame) JAGE_CHECK(f.frame(frame));
    f.world.get<jage::scene::Transform>(bright)->position = {0, 1, 0};
    f.world.advance_tick();
    double worst = 0;
    for (const int end = frame + 30; frame < end; ++frame) {
        JAGE_CHECK(f.frame(frame));
        worst = std::max(worst, std::fabs(f.at(16, 32) / f.at(48, 32) - 1.0));
    }
    std::printf("    while adapting from EV100 %.3f to %.3f: largest left to right difference %.5f\n", grey_ev100(0.09), grey_ev100(0.36), worst);
    JAGE_CHECK(worst < 1e-3);
}

// A cut from an Auto to a Fixed frame camera resets the adaptation before any camera records: an Auto second screen camera starts from its own EV100.
JAGE_TEST(exposuregpu, a_cut_to_a_fixed_frame_camera_leaves_no_second_camera_on_the_old_exposure) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.0009f);
    f.camera().viewport = {0.5f, 0, 0.5f, 1};
    f.camera().priority = 1;
    const jage::ecs::Entity left = f.world.create<jage::scene::Transform, rn::Camera>();
    *f.world.get<jage::scene::Transform>(left) = *f.world.get<jage::scene::Transform>(f.cam);
    *f.world.get<rn::Camera>(left) = f.camera();
    f.world.get<rn::Camera>(left)->viewport = {0, 0, 0.5f, 1};
    f.world.get<rn::Camera>(left)->priority = 0;
    f.world.advance_tick();
    int frame = 0;
    for (; frame < 60; ++frame) JAGE_CHECK(f.frame(frame));
    const double adapted = f.ev();
    f.camera().exposure_mode = rn::ExposureMode::Fixed;
    f.world.advance_tick();
    JAGE_CHECK(f.frame(frame));
    const double ratio = f.at(16, 32) / f.at(48, 32);
    std::printf("    adapted to EV100 %.3f, then the frame camera Fixed at 15: the Auto second camera over the frame camera %.4f\n", adapted, ratio);
    JAGE_CHECK(adapted < 10 && std::fabs(ratio - 1.0) < 1e-3);
}

// A compensation set from code beyond its range enters at 15 stops: one frame of 1e30 and the adaptation is back within seconds.
JAGE_TEST(exposuregpu, a_huge_compensation_from_code_enters_within_its_range_and_the_adaptation_recovers) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(0.09f);
    const double target = grey_ev100(0.09);
    int frame = 0;
    for (; frame < 12; ++frame) JAGE_CHECK(f.frame(frame));
    bool finite = true;
    for (const float c : {1e30f, -1e30f}) {
        f.camera().exposure_compensation = c;
        f.world.advance_tick();
        JAGE_CHECK(f.frame(frame++));
        finite = finite && std::isfinite(f.ev()) && std::isfinite(f.centre());
        f.camera().exposure_compensation = 0;
        f.world.advance_tick();
        for (const int end = frame + 300; frame < end; ++frame) { JAGE_CHECK(f.frame(frame)); finite = finite && std::isfinite(f.ev()) && std::isfinite(f.centre()); }
        std::printf("    one frame of %g stops, ten seconds after: EV100 %.4f (target %.4f), centre %.4f\n", static_cast<double>(c), f.ev(), target, f.centre());
        JAGE_CHECK(finite && std::fabs(f.ev() - target) < 0.05 && std::fabs(f.centre() - 0.18) < 0.01);
    }
}

// The debug view classifies the exposed scene before grading and the display transform: an exposed 4 is red with Neutral on.
JAGE_TEST(exposuregpu, the_exposure_debug_view_reads_the_exposed_scene_before_the_display_transform) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    (void)f.unlit(4.0f);
    f.camera().exposure_mode = rn::ExposureMode::Fixed;
    f.camera().post_processing = true;
    f.world.advance_tick();
    f.s.exposure_debug = true;
    f.s.display_transform = rn::TonemappingMode::Neutral;
    JAGE_CHECK(f.frame(0));
    const std::size_t i = (32u * 64u + 32u) * 4u;
    std::printf("    an exposed 4 under Neutral: %.3f %.3f %.3f\n", static_cast<double>(f.px[i]), static_cast<double>(f.px[i + 1]), static_cast<double>(f.px[i + 2]));
    JAGE_CHECK(f.px[i] > 0.99f && f.px[i + 1] < 0.01f && f.px[i + 2] < 0.01f);
}

// A night sky of 0.001 cd/m2 under a camera fixed at EV100 -10: the bake keeps the ambient and the reflection it gives (half floats would lose them).
JAGE_TEST(exposuregpu, a_dim_sky_keeps_its_ambient_and_its_reflection_through_the_environment_bake) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    const float sky = static_cast<float>(0.001 / rn::kReferenceLuminance);
    f.camera().clear_color = {sky, sky, sky, 1};
    f.camera().exposure_mode = rn::ExposureMode::Fixed;
    f.camera().ev100 = -10;
    (void)f.world.create<rn::Environment>();
    rn::GpuMaterial diffuse;
    diffuse.base_color[0] = diffuse.base_color[1] = diffuse.base_color[2] = 1; diffuse.smoothness = 0; diffuse.flags = rn::kSpecularHighlightsOff | rn::kEnvironmentReflectionsOff;
    const jage::ecs::Entity rough = f.add(diffuse, "Lit");
    JAGE_CHECK(f.frame(0));
    const double ambient = f.centre();
    rn::GpuMaterial mirror;
    mirror.base_color[0] = mirror.base_color[1] = mirror.base_color[2] = 1; mirror.metallic = 1; mirror.smoothness = 1; mirror.flags = rn::kSpecularHighlightsOff;
    (void)f.add(mirror, "Lit", 1);
    JAGE_CHECK(f.frame(1));
    const double reflection = f.centre();
    (void)rough;
    const double shown = static_cast<double>(sky) * rn::pre_exposure(-10);
    std::printf("    the sky shown at EV100 -10: %.4f; a white diffuse floor under it %.4f, a mirror %.4f\n", shown, ambient, reflection);
    JAGE_CHECK(ambient > 0.5 * shown && ambient < 1.2 * shown && reflection > 0.5 * shown && reflection < 1.2 * shown);
}

// A custom reflection keeps its own bake scale: a black or a night sky beside it never clips a bright cubemap.
JAGE_TEST(exposuregpu, a_bright_custom_reflection_under_a_black_or_a_night_sky_keeps_its_values) {
    Jobs jobs;
    auto mirror_under = [](float sky) {
        Flat f;
        if (!f.dev || !f.ok) return -1.0;
        const std::vector<std::uint8_t> white(16u * 8u * 4u, 255);
        (void)f.renderer->textures().add_rgba8("flat/white", 16, 8, white, false);
        rn::SkyboxMaterial pano;
        pano.shader = std::string(rn::kPanoramaSky);
        pano.textures["panorama"] = "flat/white";
        pano.floats["exposure"] = 4;
        f.renderer->bind_skybox(78100, pano);
        f.camera().clear_color = {sky, sky, sky, 1};
        f.camera().exposure_mode = rn::ExposureMode::Fixed;
        f.camera().ev100 = 17;
        const jage::ecs::Entity env = f.world.create<rn::Environment>();
        f.world.get<rn::Environment>(env)->reflection_mode = rn::ReflectionMode::Custom;
        f.world.get<rn::Environment>(env)->custom_reflection.id = 78100;
        rn::GpuMaterial mirror;
        mirror.base_color[0] = mirror.base_color[1] = mirror.base_color[2] = 1; mirror.metallic = 1; mirror.smoothness = 1; mirror.flags = rn::kSpecularHighlightsOff;
        (void)f.add(mirror, "Lit");
        return f.frame(0) ? f.centre() : -1.0;
    };
    const double day = mirror_under(0.5f), night = mirror_under(static_cast<float>(0.001 / rn::kReferenceLuminance)), black = mirror_under(0);
    if (!jage::test::require_graphics_device(day >= 0, "auto exposure")) return;
    std::printf("    a mirror of a custom reflection of 4 at EV100 17 (shown 1): under a day sky %.4f, a night sky %.4f, a black sky %.4f\n", day, night, black);
    JAGE_CHECK(day > 0.7 && day < 1.3 && std::fabs(night / day - 1) < 0.02 && std::fabs(black / day - 1) < 0.02);
}

// Before the first whole picture a standing camera takes a far metering at once; one that flies adapts, whatever still arrives.
JAGE_TEST(exposuregpu, a_start_among_unfinished_pictures_ends_when_the_camera_moves_off) {
    Jobs jobs;
    for (const bool flies : {false, true}) {
        Flat f;
        if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
        JAGE_CHECK(f.ok);
        f.camera().clear_color = {0.09f, 0.09f, 0.09f, 1};
        jage::rhi::TextureDesc td;
        td.width = f.s.width; td.height = f.s.height;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::RenderTarget | jage::rhi::TextureUsage::Sampled;
        td.name = "exposure-start";
        const jage::rhi::TextureHandle target = f.dev->create_texture(td);
        jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
        double widest = 0, beyond = 0, before = 0;
        for (int i = 0; i < 60; ++i) {
            if (flies) f.world.get<jage::scene::Transform>(f.cam)->position.x = 0.2f * static_cast<float>(i);
            if (i == 20) f.camera().clear_color = {0.0009f, 0.0009f, 0.0009f, 1};  // what arrives is far darker
            f.world.advance_tick();
            f.s.time_seconds = i / 30.0;
            f.dev->begin_frame();
            jage::rendergraph::Graph g(*f.dev);
            g.begin();
            const jage::rendergraph::TextureId id = g.import_texture(target, state, "exposure-start");
            f.renderer->render(f.world, g, id, f.s);
            f.renderer->note_partial_picture();
            g.export_resource(id, jage::rhi::ResourceState::ShaderRead);
            JAGE_CHECK(g.compile());
            g.execute();
            state = g.final_state(id);
            f.dev->end_frame();
            const double to = static_cast<double>(f.renderer->stats().exposure_target_ev100);
            if (i >= 15) {
                widest = std::max(widest, std::fabs(f.ev() - before));
                beyond = std::max(beyond, std::fabs(f.ev() - before) - std::fabs(to - before) * (1 - std::exp(-1.0 / 30 / (to > before ? 0.4 : 1.5))) - 0.0101);
            }
            before = f.ev();
        }
        f.dev->wait_idle();
        JAGE_CHECK(f.renderer->stats().exposure_waits);
        f.dev->destroy(target);
        std::printf("    a camera that %s: the widest step %.3f EV, beyond the adaptation %.4f\n", flies ? "flies" : "stands", widest, beyond);
        JAGE_CHECK(flies ? beyond <= 0 && widest > 0.05 : widest > 5);
    }
}

// A solid background is a scene value like the sky: it takes the pre-exposure, so metering it holds the exposure where it is.
JAGE_TEST(exposuregpu, a_solid_colour_background_meters_as_a_scene_value_and_the_exposure_holds) {
    Jobs jobs;
    Flat f;
    if (!jage::test::require_graphics_device(f.dev, "auto exposure")) return;
    JAGE_CHECK(f.ok);
    f.camera().clear_color = {0.09f, 0.09f, 0.09f, 1};
    f.world.advance_tick();
    const double target = grey_ev100(0.09);
    double lowest = 99, highest = -99;
    for (int i = 0; i < 120; ++i) { JAGE_CHECK(f.frame(i)); if (i >= 30) { lowest = std::min(lowest, f.ev()); highest = std::max(highest, f.ev()); } }
    std::printf("    EV100 from one second on: %.4f to %.4f (target %.4f), centre %.4f\n", lowest, highest, target, f.centre());
    JAGE_CHECK(std::fabs(lowest - target) < 0.05 && std::fabs(highest - target) < 0.05 && std::fabs(f.centre() - 0.18) < 0.01);
}

// Pre-exposure once: every forward path of the engine's scenes doubles from EV100 15 to 14, pixel by pixel, but the toon outline's ink.
JAGE_TEST(exposuregpu, every_forward_path_of_the_engines_scenes_doubles_from_ev100_15_to_14) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("exposure-tests", true);
    if (!jage::test::require_graphics_device(dev, "auto exposure")) return;
    Jobs jobs;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const float ink[3] = {0.05f, 0.02f, 0.08f};  // the test scene's outline colour
    auto check = [&](const char* name, auto build, rn::RenderSettings s) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        jage::ecs::Entity cam;
        JAGE_CHECK(build(renderer, world, cam, error));
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->post_processing = false; c->msaa = 1; c->exposure_mode = rn::ExposureMode::Fixed;
        s.msaa = 1;
        std::vector<float> a, b;
        c->ev100 = 15; world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, a, error) && renderer.render_to_float(world, s, a, error));
        c->ev100 = 14; world.advance_tick();
        JAGE_CHECK(renderer.render_to_float(world, s, b, error));
        std::uint32_t doubled = 0, inked = 0, other = 0;
        for (std::size_t i = 0; i + 3 < a.size() && a.size() == b.size(); i += 4) {
            bool twice = true, as_ink = true;
            for (std::size_t ch = 0; ch < 3; ++ch) {
                twice = twice && std::fabs(b[i + ch] - 2 * a[i + ch]) <= 2e-3f * std::fabs(a[i + ch]) + 2e-6f;
                as_ink = as_ink && std::fabs(a[i + ch] - ink[ch]) < 2e-3f && std::fabs(b[i + ch] - ink[ch]) < 2e-3f;
            }
            if (twice) ++doubled; else if (as_ink) ++inked;
            else if (++other <= 3) std::printf("    %s pixel %zu: %.5f %.5f %.5f at 15, %.5f %.5f %.5f at 14\n", name, i / 4, static_cast<double>(a[i]), static_cast<double>(a[i + 1]), static_cast<double>(a[i + 2]), static_cast<double>(b[i]), static_cast<double>(b[i + 1]), static_cast<double>(b[i + 2]));
        }
        std::printf("    %s: %u pixels doubled, %u of the outline's ink, %u else\n", name, doubled, inked, other);
        JAGE_CHECK(!a.empty() && other == 0);
    };
    check("test scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::TestScene t; const bool ok = rn::build_test_scene(r, w, t, e); cam = t.camera; return ok; }, rn::test_scene_settings());
    check("material layers scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::UrpShaderScene t; const bool ok = rn::build_urp_shader_scene(r, w, t, e); cam = t.camera; return ok; }, rn::urp_shader_scene_settings());
    check("decal scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::DecalScene t; const bool ok = rn::build_decal_scene(r, w, t, rn::DecalSettings::Technique::DBuffer, e); cam = t.camera; return ok; }, rn::decal_scene_settings());
    check("shader graph scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { return rn::test::build_graph_scene(r, w, cam, e); }, rn::test_scene_settings());
    check("impostor scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::ImpostorScene t; const bool ok = rn::build_impostor_scene(r, w, t, e, rn::impostor_scene_settings()); cam = t.camera; return ok; }, rn::impostor_scene_settings());
    check("sprite scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::SpriteScene t; const bool ok = rn::build_sprite_scene(r, w, t, e); cam = t.camera; return ok; }, rn::sprite_scene_settings());
    check("HLOD scene", [](rn::Renderer& r, jage::ecs::World& w, jage::ecs::Entity& cam, std::string& e) { rn::HlodSceneSpec spec; spec.instances = 2000; spec.extent = 1024; rn::HlodScene t; const bool ok = rn::build_hlod_scene(r, w, spec, rn::test_scene_settings(), t, e); cam = t.camera; return ok; }, rn::test_scene_settings());
}
