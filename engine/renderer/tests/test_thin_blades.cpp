// Blades thinner than a pixel at several samples a pixel (manual 15, "Specular anti-aliasing"): what a triangle interpolates stays between its corners' values.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/mesh.hpp"
#include "jage/core/rng.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace json = jage::core::json;

namespace {
constexpr std::uint64_t kBlades = 4091300, kGround = 4091301;

// A stretch of blades 1 to 3 mm wide, 6 to 22 cm high, bent and tapered to a point, dark at the foot and light at the tip by their vertex colour and by v.
jage::assets::MeshPrimitive blades(std::uint32_t count) {
    jage::assets::MeshPrimitive m;
    m.name = "thin-blades";
    jage::core::Rng rng = jage::core::Rng::stream(7, "thin-blades");
    const auto in = [&](float lo, float hi) { return lo + (hi - lo) * rng.uniform_f32(); };
    for (std::uint32_t k = 0; k < count; ++k) {
        const float x = in(-3, 3), z = -in(0.6f, 9), yaw = in(0, 6.2831853f), wide = in(0.0005f, 0.0015f), high = in(0.06f, 0.22f), lean = in(0.1f, 1.2f);
        const float ax = std::cos(yaw), az = std::sin(yaw);  // across the blade; it leans at a right angle to that
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        for (std::uint32_t i = 0; i <= 4; ++i) {
            const float t = static_cast<float>(i) / 4, half = wide * (1.0f - t), out = lean * high * t * t, up = high * t * (1.0f - 0.35f * lean * t);
            const float slope = 2 * lean * t, l = 1.0f / std::sqrt(1 + slope * slope);
            for (const float side : {-1.0f, 1.0f}) {
                if (i == 4 && side > 0) break;
                m.positions.push_back({x + ax * half * side - az * out, up, z + az * half * side + ax * out});
                // round across, as grass is modelled: the two edges look 50 degrees apart
                const float nx = az * l + ax * 0.45f * side, ny = slope * l, nz = -ax * l + az * 0.45f * side, n = 1.0f / std::sqrt(nx * nx + ny * ny + nz * nz);
                m.normals.push_back({nx * n, ny * n, nz * n});
                m.tangents.push_back({ax, 0, az, 1});
                m.uv0.push_back({0.5f + 0.5f * side, t});
                m.colors.push_back({t, 1, 1, 1});
            }
        }
        for (std::uint32_t i = 0; i < 3; ++i) for (const std::uint32_t v : {0u, 1u, 3u, 0u, 3u, 2u}) m.indices.push_back(base + i * 2 + v);
        for (const std::uint32_t v : {6u, 7u, 8u}) m.indices.push_back(base + v);
    }
    m.bounds_min = {-3.5f, 0, -9.5f};
    m.bounds_max = {3.5f, 0.3f, 0};
    return m;
}

enum class Shade { One, VertexColour };
constexpr const char* kShade[] = {"one colour", "light through the tip by the vertex colour's third power"};

// Lit in a graph, with light through the blade as emission that grows from foot to tip with the third power of what the triangle interpolates.
std::uint32_t blade_material(rn::Renderer& renderer, Shade shade, std::string& error) {
    namespace sg = jage::shadergraph;
    sg::Graph g = sg::new_graph("thin-blades", sg::TargetMaterial::Lit);
    std::string input, call, through;
    json::Object settings;
    settings.emplace_back("function", json::Value("BladeColour"));
    settings.emplace_back("source_type", json::Value("string"));
    constexpr const char* kThrough[] = {"0.0", "At.x", "At.y", "At.y * 5.0"};
    settings.emplace_back("body", json::Value(std::string("float t = ") + kThrough[static_cast<int>(shade)] + "; Out = float3(0.20, 0.24, 0.08) * (t * t * t);"));
    for (const int id : {0, 1}) {
        json::Object port;
        port.emplace_back("id", json::Value(static_cast<std::int64_t>(id)));
        port.emplace_back("name", json::Value(id == 0 ? "At" : "Out"));
        port.emplace_back("type", json::Value(id == 0 ? "vector4" : "vector3"));
        settings.emplace_back(id == 0 ? "inputs" : "outputs", json::Value(json::Array{json::Value(std::move(port))}));
    }
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.Emission") through = b;
    if ((through.empty() && !sg::add_block(g, "SurfaceDescription.Emission", through, error)) ||
        !sg::add_node(g, "VertexColor", 0, 0, json::Value(json::Object{}), input, error) || !sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(settings)), call, error) ||
        !sg::connect(g, input, 0, call, 0, error) || !sg::connect(g, call, 1, through, 0, error))
        return 0;
    std::vector<std::string> issues;
    const std::string key = std::string("thin-blades/") + kShade[static_cast<int>(shade)];
    json::Value material = sg::default_material(g, key, key);
    const std::uint32_t index = rn::add_graph_material(renderer.materials(), renderer.textures(), key, g, key, material, {}, sg::GenerateOptions{}, issues);
    if (!issues.empty()) { error = issues.front(); return 0; }
    return index;
}

struct Flashes { std::uint32_t pixels = 0, frames = 0, at = 0; double brightest = 0, typical = 0; };

double luminance(const float* p) { return 0.2126 * static_cast<double>(p[0]) + 0.7152 * static_cast<double>(p[1]) + 0.0722 * static_cast<double>(p[2]); }

// The walk over the blades towards a low sun; a flash is a pixel 25 times over the median of the 5 x 5 around it, so one of its four samples stands 100 times over.
bool walk(jage::rhi::Device& device, Shade shade, std::uint32_t samples, std::span<const std::uint32_t> frames, Flashes& out) {
    rn::Renderer renderer(device);
    jage::ecs::World world;
    std::string error;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const std::uint32_t grass = renderer.init(error) ? blade_material(renderer, shade, error) : 0;
    if (grass == 0) { std::printf("    %s\n", error.c_str()); return false; }
    renderer.bind_mesh(kBlades, renderer.meshes().add_primitive("thin-blades", blades(26000)));
    renderer.bind_mesh(kGround, renderer.meshes().add_primitive("thin-blades/ground", rn::make_plane(12, 1)));
    renderer.bind_material(kBlades, grass);
    rn::GpuMaterial earth;
    earth.sampler = renderer.textures().sampler();
    earth.base_color[0] = 0.09f; earth.base_color[1] = 0.10f; earth.base_color[2] = 0.05f;
    renderer.bind_material(kGround, renderer.materials().add("thin-blades/earth", earth, "Lit", false, false));
    for (const std::uint64_t id : {kBlades, kGround}) {
        const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(e)->mesh.id = id;
        world.get<rn::MeshRenderer>(e)->material.id = id;
    }
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-14, 195, 0);
    rn::Light* light = world.get<rn::Light>(sun);
    light->kind = rn::LightKind::Directional;
    light->shadows = false;
    rn::set_reference_intensity(*light, 3.0f);
    const auto eye = world.create<jage::scene::Transform, rn::Camera>();
    rn::Camera* cam = world.get<rn::Camera>(eye);
    cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = samples; cam->main = true; cam->post_processing = false;
    cam->exposure_mode = rn::ExposureMode::Fixed;
    cam->clear_flags = rn::CameraClearFlags::SolidColor;
    cam->clear_color = {0.35f, 0.45f, 0.50f, 1};
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 960; s.height = 540; s.msaa = samples; s.post = false; s.post_effects = false; s.shadows = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::vector<float> px, near(25);
    out = {};
    for (const std::uint32_t f : frames) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(eye);
        t->position = {0.004f * static_cast<float>(f), 1.1f, 1.4f - 0.021f * static_cast<float>(f)};
        t->rotation = rn::quat_from_euler_degrees(-22, 0, 0);
        world.advance_tick();
        if (!renderer.render_to_float(world, s, px, error)) { std::printf("    %s\n", error.c_str()); return false; }
        if (f == frames.front() && samples > 1 && renderer.forward_samples(s, *cam) != samples) { std::printf("    not run: the device draws %u samples a pixel\n", renderer.forward_samples(s, *cam)); return true; }
        std::vector<float> light_of(px.size() / 4);
        for (std::size_t i = 0; i < light_of.size(); ++i) light_of[i] = static_cast<float>(luminance(&px[i * 4]));
        std::uint32_t here = 0;
        for (std::uint32_t y = 2; y + 2 < s.height; ++y)
            for (std::uint32_t x = 2; x + 2 < s.width; ++x) {
                const std::size_t i = std::size_t{y} * s.width + x;
                if (static_cast<double>(light_of[i]) > out.brightest) { out.brightest = static_cast<double>(light_of[i]); out.at = f; }
                if (light_of[i] < 0.25f) continue;
                for (std::size_t k = 0; k < 25; ++k) near[k] = light_of[i + k % 5 - 2 + (k / 5) * s.width - 2 * std::size_t{s.width}];
                std::nth_element(near.begin(), near.begin() + 12, near.end());
                if (light_of[i] > 25 * std::max(near[12], 0.01f)) ++here;
            }
        std::nth_element(light_of.begin(), light_of.begin() + static_cast<std::ptrdiff_t>(light_of.size() / 2), light_of.end());
        out.typical = std::max(out.typical, static_cast<double>(light_of[light_of.size() / 2]));
        out.pixels += here;
        out.frames += here != 0 ? 1 : 0;
        if (here != 0) std::printf("    a flash in frame %u\n", f);
    }
    std::printf("    %s, %u samples: %u flashes in %u of %zu frames, the brightest pixel %.2f in frame %u, the middle one %.3f\n", kShade[static_cast<int>(shade)], samples, out.pixels, out.frames, frames.size(), out.brightest, out.at, out.typical);
    return true;
}
}  // namespace

namespace {
constexpr std::uint32_t kFrames[] = {3, 24, 41, 100, 105};  // the five of 120 that flashed
void no_flash(std::initializer_list<Shade> shades) {
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("thin-blades", true);
    if (!jage::test::require_graphics_device(dev, "thin blades")) return;
    for (const Shade shade : shades) {
        Flashes seen;
        JAGE_CHECK(walk(*dev, shade, 4, kFrames, seen));
        JAGE_CHECK(seen.pixels == 0 && seen.brightest < 1.2);
    }
}
}  // namespace

// Bug: a vertex colour was read at the pixel's centre, which a blade seen from its edge misses by many times its own width: the colour ran far past its corners' and flashed for one frame.
JAGE_TEST(thin_blades, a_walk_over_blades_lit_through_by_their_vertex_colour_shows_no_flash_at_four_samples) { no_flash({Shade::One, Shade::VertexColour}); }

namespace {
// A Custom Function `body` of At to Out.
json::Value function_of(std::string_view body) {
    json::Array ports;
    for (const char* name : {"At", "Out"}) {
        json::Object port;
        port.emplace_back("id", json::Value(static_cast<std::int64_t>(ports.size())));
        port.emplace_back("name", json::Value(name));
        port.emplace_back("type", json::Value("vector4"));
        ports.push_back(json::Value(std::move(port)));
    }
    json::Array out{ports.back()};
    ports.pop_back();
    json::Object o;
    o.emplace_back("function", json::Value("Still"));
    o.emplace_back("source_type", json::Value("string"));
    o.emplace_back("body", json::Value(std::string(body)));
    o.emplace_back("inputs", json::Value(std::move(ports)));
    o.emplace_back("outputs", json::Value(std::move(out)));
    return json::Value(std::move(o));
}

// Flat boards of random turn and place, `half` metres to each side of their middle line, with metres as their coordinates.
jage::assets::MeshPrimitive boards(std::uint32_t count, float least, float most) {
    jage::assets::MeshPrimitive m;
    m.name = "thin-blades/boards";
    jage::core::Rng rng = jage::core::Rng::stream(11, "thin-blades/boards");
    const auto pick = [&](float lo, float hi) { return lo + (hi - lo) * rng.uniform_f32(); };
    for (std::uint32_t k = 0; k < count; ++k) {
        const float x = pick(-2.8f, 2.8f), y = pick(-1.5f, 1.5f), z = pick(-0.4f, 0.4f), a = pick(0, 6.2831853f), half = pick(least, most), lift = pick(-0.02f, 0.02f), ax = std::cos(a), ay = std::sin(a);
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        for (const auto& [along, across] : {std::pair{-0.4f, -1.0f}, std::pair{0.4f, -1.0f}, std::pair{0.4f, 1.0f}, std::pair{-0.4f, 1.0f}}) {
            m.positions.push_back({x + ax * along - ay * half * across, y + ay * along + ax * half * across, z + lift * across});
            m.normals.push_back({0, 0, 1});
            m.tangents.push_back({ax, ay, 0, 1});
            m.uv0.push_back({along, across * half});
        }
        for (const std::uint32_t v : {0u, 1u, 2u, 0u, 2u, 3u}) m.indices.push_back(base + v);
    }
    m.bounds_min = {-4, -3, -1};
    m.bounds_max = {4, 3, 1};
    return m;
}

// `mesh` before black at four samples, its light `body` of its coordinates.
bool still(jage::rhi::Device& device, const jage::assets::MeshPrimitive& mesh, std::string_view body, std::vector<float>& px) {
    namespace sg = jage::shadergraph;
    rn::Renderer renderer(device);
    jage::ecs::World world;
    std::string error, uv, call, colour;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const auto failed = [&](const std::string& why) { std::printf("    %s\n", why.c_str()); return false; };
    if (!renderer.init(error)) return failed(error);
    sg::Graph g = sg::new_graph("still", sg::TargetMaterial::Unlit);
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") colour = b;
    if (!sg::set_target(g, "render_face", json::Value("both"), error) || !sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error) ||
        !sg::add_node(g, "CustomFunction", 0, 0, function_of(body), call, error) || !sg::connect(g, uv, 0, call, 0, error) || !sg::connect(g, call, 1, colour, 0, error))
        return failed(error);
    const json::Value material = sg::default_material(g, "thin-blades/still", "thin-blades/still");
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_graph_material(renderer.materials(), renderer.textures(), "thin-blades/still", g, "thin-blades/still", material, {}, sg::GenerateOptions{}, issues);
    if (index == 0 || !issues.empty()) return failed(issues.empty() ? "no material" : issues.front());
    renderer.bind_mesh(kBlades, renderer.meshes().add_primitive(mesh.name, mesh));
    renderer.bind_material(kBlades, index);
    const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(e)->mesh.id = kBlades;
    world.get<rn::MeshRenderer>(e)->material.id = kBlades;
    const auto eye = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(eye)->position = {0, 0, 3};
    rn::Camera* cam = world.get<rn::Camera>(eye);
    cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 100; cam->msaa = 4; cam->main = true; cam->post_processing = false;
    cam->clear_flags = rn::CameraClearFlags::SolidColor;
    cam->clear_color = {0, 0, 0, 1};
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 480; s.height = 270; s.msaa = 4; s.post = false; s.post_effects = false; s.shadows = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    world.advance_tick();
    return renderer.render_to_float(world, s, px, error) || failed(error);
}
}  // namespace

// Bug: one sample of infinite light, or of none a number says, went through the resolve and took its whole pixel with it. A bright finite one is no fault and stays.
JAGE_TEST(thin_blades, a_sample_of_infinite_or_undefined_light_leaves_its_pixel_a_number_and_a_bright_one_stays) {
    const jage::jobs::ScopedStart pool;
    auto dev = jage::test::try_create_native_device("thin-blades", true);
    if (!jage::test::require_graphics_device(dev, "thin blades")) return;
    std::vector<float> px;
    if (!still(*dev, boards(12, 0.2f, 0.3f), "Out = At.x < -0.2 ? asfloat(0x7F800000u) : At.x < 0.0 ? asfloat(0x7FC00000u) : 3000.0;", px)) { JAGE_CHECK(false); return; }
    std::size_t undefined = 0, glints = 0, most = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        undefined += std::isfinite(px[i]) ? 0u : 1u;
        glints += px[i] == 3000.0f ? 1u : 0u;
        most += px[i] == 65504.0f ? 1u : 0u;
    }
    std::printf("    %zu pixels without a number, %zu at 3000, %zu at the most a target holds\n", undefined, glints, most);
    JAGE_CHECK(undefined == 0 && glints > 1000 && most > 500);
}
