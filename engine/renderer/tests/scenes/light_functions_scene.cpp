// source: own, manual 15 "Light cookies"

// The dark room of the light cookies and IES profiles: the acceptance scene, `jage lights` and the probes (manual 15).
#include "light_functions_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

#include "probe_failure.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

assets::Image light_cookie_image(LightCookiePattern pattern, std::uint32_t side) {
    assets::Image img;
    img.width = img.height = std::max(side, 4u);
    img.srgb = false;
    img.channels = 1;
    img.pixels.resize(static_cast<std::size_t>(img.width) * img.height * 4);
    const float n = static_cast<float>(img.width);
    for (std::uint32_t y = 0; y < img.height; ++y)
        for (std::uint32_t x = 0; x < img.width; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / n, v = (static_cast<float>(y) + 0.5f) / n;
            float value = 0;
            if (pattern == LightCookiePattern::Quadrants) value = v < 0.5f ? (u < 0.5f ? 1.0f : 0.0f) : (u < 0.5f ? 128.0f / 255.0f : 64.0f / 255.0f);
            else if (pattern == LightCookiePattern::Block) value = std::abs(u - 0.5f) < 0.25f && std::abs(v - 0.5f) < 0.25f ? 1.0f : 0.0f;
            else {
                const float dx = u - 0.5f, dy = v - 0.5f, radius = std::sqrt(dx * dx + dy * dy) * 2.0f;
                const float rings = 0.62f + 0.38f * std::cos(radius * 34.0f);
                const float lens = radius < 0.22f ? 1.0f : radius < 0.94f ? 0.35f + 0.45f * rings * (1.0f - 0.5f * radius) : 0.0f;
                const bool bar = std::abs(dy) < 0.03f || std::abs(dx - 0.22f) < 0.02f || std::abs(dx + 0.22f) < 0.02f;
                value = bar ? lens * 0.08f : lens;
            }
            const std::uint8_t level = static_cast<std::uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
            std::uint8_t* texel = &img.pixels[(static_cast<std::size_t>(y) * img.width + x) * 4];
            texel[0] = texel[1] = texel[2] = level;
            texel[3] = 255;
        }
    return img;
}

bool add_light_cookie(Renderer& renderer, std::uint64_t asset_id, LightCookiePattern pattern, std::uint32_t side) {
    const assets::Image img = light_cookie_image(pattern, side);
    const std::vector<assets::Image> mips = assets::build_mips(img, assets::TextureRole::Mask, kLightCookieMaxSide);
    const char* const name = pattern == LightCookiePattern::Quadrants ? "pattern/quadrants" : pattern == LightCookiePattern::Block ? "pattern/block" : "pattern/grille";
    return bind_light_cookie(renderer, asset_id, std::string(name) + "/" + std::to_string(img.width), mips, Renderer::AssetOwner::Caller);
}

std::string light_profile_pattern_text(LightProfilePattern pattern) {
    if (pattern == LightProfilePattern::Ramp) {
        std::vector<double> vertical, candela;
        for (int i = 0; i <= 9; ++i) { vertical.push_back(10.0 * i); candela.push_back(1000.0 * (1.0 - i / 9.0)); }
        return assets::light_profile_text(vertical, {0.0}, candela);
    }
    if (pattern == LightProfilePattern::Compass) {
        const double share[5] = {1.0, 0.5, 0.25, 0.75, 1.0};
        std::vector<double> candela;
        for (const double s : share) { candela.push_back(80.0); candela.push_back(80.0 * s); candela.push_back(0.0); }
        return assets::light_profile_text({0.0, 30.0, 90.0}, {0.0, 90.0, 180.0, 270.0, 360.0}, candela);
    }
    const double ring[19] = {900, 950, 1000, 980, 900, 760, 560, 330, 160, 70, 30, 12, 5, 2, 0, 0, 0, 0, 0};
    std::vector<double> vertical, candela;
    for (int i = 0; i < 19; ++i) { vertical.push_back(5.0 * i); candela.push_back(ring[i]); }
    return assets::light_profile_text(vertical, {0.0}, candela);
}

bool add_light_profile(Renderer& renderer, std::uint64_t asset_id, LightProfilePattern pattern) {
    const char* const name = pattern == LightProfilePattern::Ramp ? "pattern/ramp.ies" : pattern == LightProfilePattern::Compass ? "pattern/compass.ies" : "pattern/downlight.ies";
    assets::LightProfile profile;
    std::string error;
    return assets::parse_light_profile(light_profile_pattern_text(pattern), name, profile, error) && bind_light_profile(renderer, asset_id, name, profile, Renderer::AssetOwner::Caller);
}

bool build_light_room(Renderer& renderer, ecs::World& world, LightRoom& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const std::uint32_t cube = renderer.meshes().add_primitive("light-room/cube", make_cube(1));
    if (cube == 0) { error = "the room's cube did not upload"; return false; }
    GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = 0.55f; m.base_color[1] = 0.54f; m.base_color[2] = 0.52f;
    m.smoothness = 0.1f;
    const std::uint32_t plaster = renderer.materials().add("light-room/plaster", m, "Lit", false, false);
    std::uint64_t next_id = 3269500;
    const auto place = [&](const schema::Vec3& at, ecs::TypeId type) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), type};
        const ecs::Entity e = world.create(types);
        world.get<scene::Transform>(e)->position = at;
        return e;
    };
    const auto box = [&](const schema::Vec3& at, const schema::Vec3& size) {
        const ecs::Entity e = place(at, ecs::type_id<MeshRenderer>());
        world.get<scene::Transform>(e)->scale = size;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, plaster);
        return e;
    };
    out.environment = place({}, ecs::type_id<Environment>());
    Environment* env = world.get<Environment>(out.environment);
    env->ambient_mode = AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->reflection_intensity = 0;
    env->fog = false;
    out.camera = place(out.eye, ecs::type_id<Camera>());
    Camera* cam = world.get<Camera>(out.camera);
    cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = 1; cam->main = true;
    cam->clear_flags = CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1};
    cam->post_processing = true;
    cam->exposure_mode = ExposureMode::Fixed;
    cam->ev100 = 3.0f;
    (void)box({0, -0.1f, -6}, {18, 0.2f, 16});
    (void)box({0, 3, out.wall - 0.2f}, {18, 6.2f, 0.4f});
    out.slab = box({0, -20, -4}, {1, 1, 0.1f});
    out.lamp = place({0.35f, 1.35f, -0.2f}, ecs::type_id<Light>());
    Light* l = world.get<Light>(out.lamp);
    l->kind = LightKind::Spot; l->unit = LightUnit::Lumen; l->intensity = 9000; l->range = 40; l->color_temperature = 5600;
    l->spot_angle = 50; l->spot_blend = 0.15f; l->shadows = true;
    world.advance_tick();
    return true;
}

std::size_t light_room_pixel(const LightRoom& room, const schema::Vec3& point, std::uint32_t width, std::uint32_t height) noexcept {
    const float half = 0.57735027f, w = static_cast<float>(width), h = static_cast<float>(height);
    const float depth = std::max(room.eye.z - point.z, 1e-3f);
    const float x = ((point.x - room.eye.x) / (depth * half * w / h) * 0.5f + 0.5f) * w, y = (0.5f - (point.y - room.eye.y) / (depth * half) * 0.5f) * h;
    const std::size_t column = static_cast<std::size_t>(std::clamp(x, 0.0f, w - 1.0f)), row = static_cast<std::size_t>(std::clamp(y, 0.0f, h - 1.0f));
    return row * width + column;
}

namespace {
constexpr std::uint64_t kCookieId = 3269001, kProfileId = 3268001;  // the mixed lamps' further patterns follow

double median_of(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct RoomSetup {
    std::string cookie = "grille";  // none, grille, quadrants, block
    std::string profile = "none";   // none, downlight, compass, ramp or an .ies file
    bool on_wall = false;           // a point light just before the back wall that shines down it, 12 cd
    float roll = 0, size = 1;
    bool slab = false;
    std::uint32_t lamps = 1;
    bool mixed = false;             // each further torch stands apart with a pattern and a size of its own
    bool shadows = true;
};

bool profile_pattern_of(std::string_view name, LightProfilePattern& out) {
    if (name == "downlight") out = LightProfilePattern::Downlight;
    else if (name == "compass") out = LightProfilePattern::Compass;
    else if (name == "ramp") out = LightProfilePattern::Ramp;
    else return false;
    return true;
}

// Binds the profile the options name: a pattern or the IES file at that path. False names the file and its line.
bool set_profile(Renderer& renderer, const std::string& name, std::string& error) {
    LightProfilePattern pattern = LightProfilePattern::Downlight;
    if (profile_pattern_of(name, pattern)) {
        if (add_light_profile(renderer, kProfileId, pattern)) return true;
        error = "the profile did not upload";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(name, bytes)) { error = "cannot read " + name; return false; }
    return load_light_profile(renderer, kProfileId, name, bytes, Renderer::AssetOwner::Caller, error);
}

bool pattern_of(std::string_view name, LightCookiePattern& out) {
    if (name == "grille") out = LightCookiePattern::Grille;
    else if (name == "quadrants") out = LightCookiePattern::Quadrants;
    else if (name == "block") out = LightCookiePattern::Block;
    else return false;
    return true;
}

// The room as the options ask: the torch's cookie and roll, the slab in the beam, further torches beside the first.
bool set_room(Renderer& renderer, ecs::World& world, LightRoom& room, const RoomSetup& setup, std::string& error) {
    if (!build_light_room(renderer, world, room, error)) return false;
    LightCookiePattern pattern = LightCookiePattern::Grille;
    const bool cookie = pattern_of(setup.cookie, pattern);
    if (cookie && !add_light_cookie(renderer, kCookieId, pattern, 512)) { error = "the cookie did not upload"; return false; }
    const bool profile = setup.profile != "none";
    if (profile && !set_profile(renderer, setup.profile, error)) return false;
    Light first = *world.get<Light>(room.lamp);
    first.cookie.id = cookie ? kCookieId : 0;
    first.cookie_size = setup.size;
    first.profile.id = profile ? kProfileId : 0;
    first.shadows = setup.shadows;
    if (setup.on_wall) {
        first.kind = LightKind::Point; first.unit = LightUnit::Candela; first.intensity = 12; first.range = 12;
        world.get<scene::Transform>(room.lamp)->position = {0, 3.4f, room.wall + 0.25f};
    }
    *world.get<Light>(room.lamp) = first;
    world.get<scene::Transform>(room.lamp)->rotation = setup.on_wall ? quat_from_euler_degrees(-90, setup.roll, 0) : quat_from_euler_degrees(0, 0, setup.roll);
    if (setup.slab) {
        scene::Transform* t = world.get<scene::Transform>(room.slab);
        t->position = {-0.9f, 1.5f, -4};
        t->scale = {1.6f, 3, 0.2f};
    }
    for (std::uint32_t i = 1; i < setup.lamps; ++i) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        const ecs::Entity e = world.create(types);
        const float step = static_cast<float>(i);
        world.get<scene::Transform>(e)->position = {0.35f - 0.1f * step, 1.35f + 0.02f * step, -0.2f};
        world.get<scene::Transform>(e)->rotation = quat_from_euler_degrees(0, 0, setup.roll + 11.0f * step);
        *world.get<Light>(e) = first;
        if (!setup.mixed) continue;
        const std::uint32_t kind = i % 3;
        world.get<scene::Transform>(e)->position = {0.35f + (i % 2 != 0 ? 1.7f : -1.7f) * static_cast<float>((i + 1) / 2), 1.35f, -0.2f};
        world.get<scene::Transform>(e)->rotation = quat_from_euler_degrees(0, 0, setup.roll);
        if (cookie) {
            world.get<Light>(e)->cookie.id = kCookieId + kind;
            if (kind != 0 && !add_light_cookie(renderer, kCookieId + kind, kind == 1 ? LightCookiePattern::Quadrants : LightCookiePattern::Block, 512 >> (2 * kind))) { error = "a further cookie did not upload"; return false; }
        }
        if (profile) {
            world.get<Light>(e)->profile.id = kProfileId + kind;
            if (kind != 0 && !add_light_profile(renderer, kProfileId + kind, kind == 1 ? LightProfilePattern::Compass : LightProfilePattern::Ramp)) { error = "a further profile did not upload"; return false; }
        }
    }
    world.advance_tick();
    return true;
}

// The GPU medians of `frames` frames after 16: the forward passes and the frame.
bool measure(r::Device& dev, const RenderSettings& s, const RoomSetup& setup, std::uint32_t frames, double& forward_ms, double& frame_ms, std::string& error) {
    Renderer renderer(dev);
    if (!renderer.init(error)) return false;
    ecs::World world;
    LightRoom room;
    if (!set_room(renderer, world, room, setup, error)) return false;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    td.name = "lights-timing-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<double> forward, frame;
    bool ok = true;
    for (std::uint32_t k = 0; forward.size() < frames && k < frames + 80 && ok; ++k) {
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "lights-timing-target");
        renderer.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; ok = false; dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        dev.wait_idle();
        const rg::FrameData& fd = graph.frame_data();
        if (k < 16 || fd.timed.empty()) continue;
        std::uint64_t opaque = 0, all = 0;
        for (const rg::PassTime& p : fd.timed) {
            all += p.gpu_ns;
            if (p.name.starts_with("forward")) opaque += p.gpu_ns;
        }
        forward.push_back(static_cast<double>(opaque) / 1e6);
        frame.push_back(static_cast<double>(all) / 1e6);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    if (ok && forward.size() < frames) { error = "the GPU timed " + std::to_string(forward.size()) + " of " + std::to_string(frames) + " frames"; ok = false; }
    forward_ms = median_of(forward);
    frame_ms = median_of(frame);
    return ok;
}

int cmd_lights(std::span<const std::string_view> args) {
    const auto usage = [] { std::printf("usage: jage lights still|cost [--cookie none|grille|quadrants|block] [--profile none|downlight|compass|ramp|<file.ies>] [--on-wall] [--roll <degrees>] [--cookie-size <n>] [--slab] [--lamps N] [--mixed] [--no-shadows] [--size WxH] [--tier low|medium|high] [--frames N] [--out <png>]\n"); return 2; };
    if (args.empty() || (args[0] != "still" && args[0] != "cost")) return usage();
    const bool still = args[0] == "still";
    std::uint32_t width = 1920, height = 1080, frames = still ? 8 : 120;
    std::string tier = "high", out;
    RoomSetup setup;
    if (!still) setup.lamps = 8;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        LightCookiePattern ignored;
        if (args[i] == "--size" && has) { if (std::sscanf(next.c_str(), "%ux%u", &width, &height) != 2 || width == 0 || height == 0) return usage(); ++i; }
        else if (args[i] == "--cookie" && has) { if (next != "none" && !pattern_of(next, ignored)) return usage(); setup.cookie = next; ++i; }
        else if (args[i] == "--profile" && has) { setup.profile = next; ++i; }
        else if (args[i] == "--on-wall" && still) setup.on_wall = true;
        else if (args[i] == "--roll" && has) { setup.roll = static_cast<float>(std::atof(next.c_str())); ++i; }
        else if (args[i] == "--cookie-size" && has) { setup.size = static_cast<float>(std::atof(next.c_str())); if (!(setup.size > 0)) return usage(); ++i; }
        else if (args[i] == "--slab") setup.slab = true;
        else if (args[i] == "--no-shadows") setup.shadows = false;
        else if (args[i] == "--mixed") setup.mixed = true;
        else if (args[i] == "--lamps" && has) { setup.lamps = static_cast<std::uint32_t>(std::clamp(std::atoi(next.c_str()), 1, 64)); ++i; }
        else if (args[i] == "--tier" && has) { if (next != "low" && next != "medium" && next != "high") return usage(); tier = next; ++i; }
        else if (args[i] == "--frames" && has) { frames = static_cast<std::uint32_t>(std::max(1, std::atoi(next.c_str()))); ++i; }
        else if (args[i] == "--out" && has && still) { out = next; ++i; }
        else return usage();
    }
    const auto fail = [](const std::string& why) { std::printf("lights: %s\n", why.c_str()); return 1; };
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return fail("a native graphics device is required");
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    RenderSettings s;
    std::vector<std::string> issues;
    render_settings_from_json(quality_preset(tier), s, issues);
    s.width = width; s.height = height;
    s.render_scale = 1;
    std::string error;
    if (still) {
        Renderer renderer(*dev);
        if (!renderer.init(error)) return fail(error);
        ecs::World world;
        LightRoom room;
        if (!set_room(renderer, world, room, setup, error)) return fail(error);
        assets::Image img;
        img.width = s.width; img.height = s.height; img.channels = 4;
        for (std::uint32_t k = 0; k < frames; ++k) if (!renderer.render_to_image(world, s, img.pixels, error)) return fail(error);
        const RenderStats& st = renderer.stats();
        std::printf("lights: %u lights, %u with a cookie or a profile\n", st.lights, st.light_functions);
        if (!out.empty()) {
            if (!platform::write_file(out, assets::encode_png(img))) return fail("cannot write " + out);
            std::printf("wrote %s (%ux%u)\n", out.c_str(), s.width, s.height);
        }
        return 0;
    }
    if (setup.cookie == "none") setup.cookie = "grille";
    if (setup.profile == "none") setup.profile = "downlight";
    RoomSetup plain = setup, cookie = setup, profile = setup;
    plain.cookie = plain.profile = "none";
    cookie.profile = "none";
    profile.cookie = "none";
    double forward[4] = {}, frame[4] = {};
    const RoomSetup* const runs[4] = {&plain, &cookie, &profile, &setup};
    for (int k = 0; k < 4; ++k) if (!measure(*dev, s, *runs[k], frames, forward[k], frame[k], error)) return fail(error);
    const double lamps = static_cast<double>(setup.lamps);
    std::printf("lights %ux%u %s, %u spot lights over the whole view, GPU ms, the median of %u frames after 16: forward passes plain | with a cookie each | with a profile each | with both | a light's cookie | a light's profile | frame plain | frame with both\n", width, height, tier.c_str(), setup.lamps, frames);
    std::printf("%.4f | %.4f | %.4f | %.4f | %.4f | %.4f | %.4f | %.4f\n", forward[0], forward[1], forward[2], forward[3], (forward[1] - forward[0]) / lamps, (forward[2] - forward[0]) / lamps, frame[0], frame[3]);
    return 0;
}

bool probe_light_cookies() {
    constexpr std::string_view kProbe = "light-cookies";
    if (light_function_record(2.0f) != 0 || light_function_record(2.0f + 5.0f / kLightFunctionSteps) != 5 || light_function_record(1.0f + 1023.0f / kLightFunctionSteps) != 1023) return probe_failed(kProbe, "a kind word's fraction does not give its record");
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null || !light_functions_capable(*dev)) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    LightRoom room;
    RoomSetup setup;
    setup.cookie = "none";
    if (!set_room(renderer, world, room, setup, error)) return probe_failed(kProbe, "scene: " + error);
    RenderSettings s = test_scene_settings();
    s.width = 192; s.height = 108; s.msaa = 1; s.post = false;
    std::vector<float> plain, masked;
    if (!renderer.render_to_float(world, s, plain, error) || renderer.stats().light_functions != 0) return probe_failed(kProbe, "the plain frame: " + error);
    if (!add_light_cookie(renderer, kCookieId, LightCookiePattern::Quadrants, 64)) return probe_failed(kProbe, "the cookie did not upload");
    world.get<Light>(room.lamp)->cookie.id = kCookieId;
    world.advance_tick();
    if (!renderer.render_to_float(world, s, masked, error) || renderer.stats().light_functions != 1) return probe_failed(kProbe, "the frame with the cookie: " + error);
    // the wall a metre left and right of the torch's axis, a metre above it: the cookie's white and black quarters
    const std::size_t white = light_room_pixel(room, {-0.65f, 2.35f, room.wall}, s.width, s.height) * 4 + 1, black = light_room_pixel(room, {1.35f, 2.35f, room.wall}, s.width, s.height) * 4 + 1;
    if (!(plain[white] > 0) || std::abs(masked[white] - plain[white]) > 0.02f * plain[white] || !(masked[black] < 0.02f * plain[black]))
        return probe_failed(kProbe, "the white quarter holds " + std::to_string(masked[white]) + " of " + std::to_string(plain[white]) + ", the black one " + std::to_string(masked[black]) + " of " + std::to_string(plain[black]));
    return true;
}

bool probe_light_profiles() {
    constexpr std::string_view kProbe = "light-profiles";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null || !light_functions_capable(*dev)) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    LightRoom room;
    RoomSetup setup;
    setup.cookie = "none";
    if (!set_room(renderer, world, room, setup, error)) return probe_failed(kProbe, "scene: " + error);
    Light* lamp = world.get<Light>(room.lamp);
    lamp->kind = LightKind::Point; lamp->unit = LightUnit::Candela; lamp->shadows = false;
    world.advance_tick();
    RenderSettings s = test_scene_settings();
    s.width = 192; s.height = 108; s.msaa = 1; s.post = false;
    std::vector<float> plain, shaped;
    if (!renderer.render_to_float(world, s, plain, error) || renderer.stats().light_functions != 0) return probe_failed(kProbe, "the plain frame: " + error);
    if (!add_light_profile(renderer, kProfileId, LightProfilePattern::Ramp)) return probe_failed(kProbe, "the profile did not upload");
    world.get<Light>(room.lamp)->profile.id = kProfileId;
    world.advance_tick();
    if (!renderer.render_to_float(world, s, shaped, error) || renderer.stats().light_functions != 1) return probe_failed(kProbe, "the frame with the profile: " + error);
    // the wall on the lamp's aim and 3.9 m beside it: 26.57 degrees off, where the ramp holds 0.7048
    const std::size_t on = light_room_pixel(room, {0.35f, 1.35f, room.wall}, s.width, s.height) * 4 + 1, off = light_room_pixel(room, {0.35f - 3.9f, 1.35f, room.wall}, s.width, s.height) * 4 + 1;
    if (!(plain[on] > 0) || !(plain[off] > 0) || std::abs(shaped[on] / plain[on] - 1.0f) > 0.03f || std::abs(shaped[off] / plain[off] - 0.7048f) > 0.03f)
        return probe_failed(kProbe, "on the aim " + std::to_string(shaped[on]) + " of " + std::to_string(plain[on]) + ", 26.57 degrees off " + std::to_string(shaped[off]) + " of " + std::to_string(plain[off]));
    return true;
}
}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("lights", "renderer", "a light's cookie and IES profile in a dark room (manual 15): a still of the torch with a pattern, rolled, behind a slab or plain, of a lamp on the wall with a profile, or the GPU cost of a light's cookie and profile over the whole view",
             "still|cost [--cookie none|grille|quadrants|block] [--profile none|downlight|compass|ramp|<file.ies>] [--on-wall] [--roll <degrees>] [--cookie-size <n>] [--slab] [--lamps N] [--mixed] [--no-shadows] [--size WxH] [--tier low|medium|high] [--frames N] [--out <png>]", &jage::renderer::cmd_lights, None,
             {.values = "cookie roll cookie-size lamps size tier frames", .paths = "profile out", .flags = "on-wall slab mixed no-shadows"});
JAGE_TEST_SCENE_PROBE("light-cookies", "renderer", &jage::renderer::probe_light_cookies);
JAGE_TEST_SCENE_PROBE("light-profiles", "renderer", &jage::renderer::probe_light_profiles);
