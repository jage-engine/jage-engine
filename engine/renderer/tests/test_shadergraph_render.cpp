// Nodes that need a draw (manual 21, "Tests"): a quad before a camera at (0, 0, 5) looking down -z, 32 x 32 RGBA16F.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mesh_census.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace rn = jage::renderer;
namespace sg = jage::shadergraph;
namespace json = jage::core::json;
using V3 = std::array<float, 3>;

namespace {
constexpr int kSize = 32;
constexpr float kPi = 3.14159265358979f;
constexpr float kCameraZ = 5.0f;

json::Value arr(std::initializer_list<float> v) { json::Array a; for (const float f : v) a.push_back(sg::float_value(f)); return json::Value(std::move(a)); }
json::Value setting(std::string_view key, json::Value v) { json::Object o; o.emplace_back(std::string(key), std::move(v)); return json::Value(std::move(o)); }
V3 sub(const V3& a, const V3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
float dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3 norm(const V3& v) { const float l = std::sqrt(dot(v, v)); return {v[0] / l, v[1] / l, v[2] / l}; }

// An object: a 4 x 4 quad in its xy plane, rotated about y and moved.
struct Placement { V3 position{0, 0, 0}; float yaw_degrees = 0; float size = 4; };
// rotation about y by the yaw (the quaternion (0, sin(a/2), 0, cos(a/2)) as a matrix)
V3 rotate_y(const V3& v, float yaw_degrees) { const float a = yaw_degrees * kPi / 180, c = std::cos(a), s = std::sin(a); return {c * v[0] + s * v[2], v[1], -s * v[0] + c * v[2]}; }
// pixel centre (row 0 at the top) to the world point on an object's plane
V3 hit(int px, int py, const Placement& o) {
    const float t30 = std::tan(30 * kPi / 180);
    const float nx = (static_cast<float>(px) + 0.5f) / kSize * 2 - 1, ny = 1 - (static_cast<float>(py) + 0.5f) / kSize * 2;
    const V3 cam = {0, 0, kCameraZ}, d = {nx * t30, ny * t30, -1}, n = rotate_y({0, 0, 1}, o.yaw_degrees);
    const float t = dot(sub(o.position, cam), n) / dot(d, n);
    return {cam[0] + t * d[0], cam[1] + t * d[1], cam[2] + t * d[2]};
}
// Default screen position at a pixel: (0, 0) at the bottom left
std::array<float, 2> screen_uv(int px, int py) { return {(static_cast<float>(px) + 0.5f) / kSize, 1 - (static_cast<float>(py) + 0.5f) / kSize}; }

struct Harness {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    std::uint32_t quad_mesh = 0;
    std::map<std::string, jage::assets::Image> images;
    int serial = 0;
    bool ok = false;
    // one world for every render (the extractor follows entities by change ticks); each render replaces the entities
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> live;
    V3 shift{0, 0, 0};  // the whole scene, camera included, moved by it
    float ev100 = 15;   // the camera's
    rn::ForwardTargets targets = rn::ForwardTargets::Auto;
    bool low_forms = false;
    Harness() {
        dev = jage::test::try_create_native_device("shadergraph-render-tests", true);
        if (!dev) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    renderer init: %s\n", error.c_str()); JAGE_CHECK(false); return; }
        const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
        const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 1, 1, full, full, 0, white);
        quad_mesh = renderer->meshes().add_vertices("sgr/quad", q.vertices, q.indices);
        ok = quad_mesh != 0;
    }
    ~Harness() { world.destroy_all(); renderer.reset(); }
    jage::assets::Image image(std::initializer_list<std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) {
        jage::assets::Image img;
        img.width = w; img.height = h;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.pixels.assign(rgba.begin(), rgba.end());
        return img;
    }
    // a graph material (unlit graphs draw both faces); `material` overrides the default material's properties and textures
    std::uint32_t material(sg::Graph g, json::Value properties = json::Value(json::Object{}), json::Value textures = json::Value(json::Object{})) {
        const std::string ref = "sgr/graph" + std::to_string(serial++);
        json::Value m = sg::default_material(g, ref, ref);
        if (properties.type() == json::Type::Object) for (const auto& [k, v] : properties.as_object()) m.find("properties")->set(k, v);
        m.set("textures", textures);
        const rn::MaterialTextureLoader load = [this](const std::string& r, jage::assets::Image& img) { const auto it = images.find(r); if (it == images.end()) return false; img = it->second; return true; };
        std::vector<std::string> issues;
        const std::uint32_t index = rn::add_graph_material(renderer->materials(), renderer->textures(), ref, g, ref, m, load, sg::GenerateOptions{}, issues);
        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        JAGE_CHECK(issues.empty());
        return index;
    }
    std::uint32_t plain(float r, float g, float b) {
        rn::MaterialAsset a;
        a.shader = "Unlit";
        a.surface.base_color = {r, g, b, 1};
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        return rn::add_material_asset(renderer->materials(), renderer->textures(), "sgr/plain" + std::to_string(serial++), a, none, issues);
    }
    struct Object { Placement place; std::uint32_t material; std::uint32_t mesh = 0; std::uint64_t mesh_asset = 0; bool skinned = false; std::uint64_t block = 0; };
    struct SunLight { float pitch = 0, yaw = 0; jage::schema::Color color{1, 1, 1, 1}; };
    // Rows of the square frame, top down
    bool render(const std::vector<Object>& objects, std::vector<float>& rgba, float time = 1.25f, bool depth_texture = false, bool opaque_texture = false, bool light = false, const rn::Environment* env = nullptr, std::uint32_t msaa = 1, const SunLight* sun = nullptr, float cam_pitch = 0.0f, const rn::RenderSettings* quality = nullptr, std::uint32_t side = kSize, bool orthographic = false) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        for (const jage::ecs::Entity e : live) world.destroy(e);
        live.clear();
        std::uint64_t id = 90000 + static_cast<std::uint64_t>(serial++) * 64;
        for (const Object& o : objects) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity e = world.create(types);
            live.push_back(e);
            if (o.block != 0) {
                JAGE_CHECK(world.add(e, jage::ecs::type_id<rn::MaterialOverride>()));
                world.get<rn::MaterialOverride>(e)->block = o.block;
            }
            if (o.skinned) JAGE_CHECK(world.add(e, jage::ecs::type_id<rn::SkinnedMesh>()));
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = {o.place.position[0] + shift[0], o.place.position[1] + shift[1], o.place.position[2] + shift[2]};
            const float a = o.place.yaw_degrees * kPi / 360;
            t->rotation = {0, std::sin(a), 0, std::cos(a)};
            t->scale = {o.place.size, o.place.size, 1};
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = o.mesh_asset != 0 ? o.mesh_asset : id++;
            mr->material.id = id++;
            if (o.mesh_asset == 0) renderer->bind_mesh(mr->mesh.id, o.mesh != 0 ? o.mesh : quad_mesh);
            renderer->bind_material(mr->material.id, o.material);
        }
        if (env != nullptr) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<rn::Environment>()};
            const jage::ecs::Entity e = world.create(types);
            live.push_back(e);
            *world.get<rn::Environment>(e) = *env;
        }
        {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
            const jage::ecs::Entity c = world.create(types);
            live.push_back(c);
            world.get<jage::scene::Transform>(c)->position = {shift[0], shift[1], kCameraZ + shift[2]};
            if (cam_pitch != 0.0f) world.get<jage::scene::Transform>(c)->rotation = rn::quat_from_euler_degrees(cam_pitch, 0, 0);
            rn::Camera* cam = world.get<rn::Camera>(c);
            cam->orthographic = orthographic;
            cam->ortho_size = 3;
            cam->fov = 60; cam->msaa = msaa; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1}; cam->ev100 = ev100;
        }
        if (light || sun != nullptr) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity l = world.create(types);
            live.push_back(l);
            world.get<jage::scene::Transform>(l)->rotation = sun != nullptr ? rn::quat_from_euler_degrees(sun->pitch, sun->yaw, 0) : rn::quat_from_euler_degrees(-30, 20, 0);
            rn::Light* li = world.get<rn::Light>(l);
            li->kind = rn::LightKind::Directional; rn::set_reference_intensity(*li, 1.5f); li->shadows = false;
            if (sun != nullptr) li->color = sun->color;
        }
        world.advance_tick();
        rn::RenderSettings s = quality != nullptr ? *quality : rn::RenderSettings{};
        s.metal_quad_guard = true;
        s.width = s.height = side;
        s.msaa = msaa;
        s.shadows = false;
        s.low_forms = low_forms;
        s.time_seconds = static_cast<double>(time);
        s.forward_targets = targets;
        if (quality == nullptr) {
            s.requires_depth_texture = depth_texture;
            s.requires_opaque_texture = opaque_texture;
            s.opaque_downsampling = 0;
        }
        std::string error;
        const bool done = renderer->render_to_float(world, s, rgba, error);
        if (!done) std::printf("    render: %s\n", error.c_str());
        return done;
    }
    static std::array<float, 4> at(const std::vector<float>& rgba, int px, int py) {
        const std::size_t i = (static_cast<std::size_t>(py) * kSize + static_cast<std::size_t>(px)) * 4;
        return {rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
    }
};

// One device and renderer for the file: each case renders its own graphs, whose materials are keyed by the serial
Harness& harness() {
    static Harness h;
    return h;
}

// an unlit graph whose BaseColor is a node output, both faces drawn
struct G {
    sg::Graph g = sg::new_graph("render-test", sg::TargetMaterial::Unlit);
    G() { std::string error; JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), error)); }
    std::string node(std::string_view kind, json::Value s = json::Value(json::Object{})) { std::string id, error; JAGE_CHECK(sg::add_node(g, kind, 0, 0, s, id, error)); if (!error.empty()) std::printf("    %s: %s\n", std::string(kind).c_str(), error.c_str()); return id; }
    void link(const std::string& a, int ap, const std::string& b, int bp) { std::string error; JAGE_CHECK(sg::connect(g, a, ap, b, bp, error)); if (!error.empty()) std::printf("    connect: %s\n", error.c_str()); }
    void set(const std::string& n, int port, json::Value v) { std::string error; JAGE_CHECK(sg::set_input(g, n, port, v, error)); if (!error.empty()) std::printf("    set: %s\n", error.c_str()); }
    std::string block(std::string_view d) { for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b; std::string id, error; JAGE_CHECK(sg::add_block(g, d, id, error)); return id; }
    void out(const std::string& n, int port) { link(n, port, block("SurfaceDescription.BaseColor"), 0); }
};

bool close(const std::array<float, 4>& got, const std::vector<float>& want, float tol, const char* what) {
    bool ok = true;
    for (std::size_t i = 0; i < want.size(); ++i) if (!(std::fabs(got[i] - want[i]) <= tol * std::max(1.0f, std::fabs(want[i])))) ok = false;
    if (!ok) {
        std::printf("    %s: got (%g %g %g), want (", what, static_cast<double>(got[0]), static_cast<double>(got[1]), static_cast<double>(got[2]));
        for (const float w : want) std::printf(" %g", static_cast<double>(w));
        std::printf(" )\n");
    }
    return ok;
}
}  // namespace

namespace {
std::uint32_t jage_graph_probe(Harness& h, const char* name, const char* body) {
    G g;
    const auto pos = g.node("Position", setting("space", json::Value("world")));
    json::Object s;
    s.emplace_back("function", json::Value(name));
    s.emplace_back("source_type", json::Value("string"));
    s.emplace_back("body", json::Value(body));
    for (const int id : {0, 1}) {
        json::Object o;
        o.emplace_back("id", json::Value(static_cast<std::int64_t>(id)));
        o.emplace_back("name", json::Value(id ? "Out" : "PositionWS"));
        o.emplace_back("type", json::Value("vector3"));
        s.emplace_back(id ? "outputs" : "inputs", json::Value(json::Array{json::Value(std::move(o))}));
    }
    const auto cf = g.node("CustomFunction", json::Value(std::move(s)));
    g.link(pos, 0, cf, 0);
    g.out(cf, 1);
    g.g.target.fog = false;
    return h.material(g.g);
}
}

JAGE_TEST(shadergraphrender, opaque_capture_distinguishes_legacy_and_unfogged_surfaces) {
    namespace p = jage::platform;
    const auto root = p::join(jage::shaders::engine_library_path(), "renderer");
    std::string graph, capture;
    JAGE_CHECK(p::read_text(p::join(root, "shadergraph.slang"), graph));
    JAGE_CHECK(p::read_text(p::join(root, "jage_gi_capture.slang"), capture));
    JAGE_CHECK(graph.contains("lit && m.fog_max < 1.0 ? kMarkOwnFog : fog)"));
    JAGE_CHECK(capture.contains("fog == kMarkOwnFog) continue;") && capture.contains("fog == kMarkFogged && !without_fog(") && capture.contains("count > 0 ? nearest"));
    G g;
    for (auto domain : {sg::ShaderDomain::Mesh, sg::ShaderDomain::Terrain, sg::ShaderDomain::TerrainHoles, sg::ShaderDomain::Vegetation}) {
        sg::GenerateOptions options;
        options.domain = domain;
        for (const bool fog : {false, true}) {
            g.g.target.fog = fog;
            auto generated = sg::generate(g.g, options);
            const auto code = sg::is_terrain_domain(domain) ? "sg_terrain_prepass_mark(surface, m.flags, false, kMarkUnfogged)" : "surface, kSGBlocks, false, kMarkUnfogged)";
            JAGE_CHECK(generated.ok && generated.source.contains(code) == !fog);
        }
    }
    g.g.target.fog = false;
    g.out(g.node("Fog"), 0);
    JAGE_CHECK(sg::generate(g.g).source.contains("surface, kSGBlocks, false, kMarkOwnFog)"));
}

JAGE_TEST(shadergraphrender, probe_level_three_samples_half_roughness) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "probe roughness")) return;
    const auto material = jage_graph_probe(h, "ProbeMiddle", R"(
        float3 ray = normalize(float3(PositionWS.xy, 1));
        float3 view = float3(-ray.xy, ray.z);
        float3 level = sg_reflection_probe_sample(view, float3(0,0,1), 3.0);
        float3 surface = environment_reflection(ray, 0.5);
        Out = float3(level.r, surface.r, sg_reflection_probe_sample(view, float3(0,0,1), 0.0).r);
    )");
    std::vector<float> img;
    if (!h.render({{{}, material}}, img)) { JAGE_CHECK(false); return; }
    float error = 0, contrast = 0;
    for (std::size_t i = 0; i < img.size(); i += 4) {
        error = std::max(error, std::abs(img[i] - img[i + 1]));
        contrast = std::max(contrast, std::abs(img[i] - img[i + 2]));
    }
    std::printf("    reflection: middle vs half %.6g, middle vs mirror %.6g\n", static_cast<double>(error), static_cast<double>(contrast));
    JAGE_CHECK(error < 0.002f && contrast > 0.01f);
}

JAGE_TEST(shadergraphrender, ggx_peak_and_grazing_gain_are_bounded) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "GGX direct lighting")) return;
    const auto material = jage_graph_probe(h, "GlossLimits", R"(
        float3 n = float3(0,0,1);
        float3 l = float3(sqrt(15.0) / 4.0, 0, 0.25);
        float peak = direct_brdf_specular_of(n, n, 1.0/128, 1.0/16384, n);
        float rim = direct_brdf_specular_of(n, reflect(-l, n), 1.0, 1.0, l);
        Out = float3(peak / 16384, rim, grazing_edge(n, float3(0, sqrt(0.75), 0.5)));
    )");
    std::vector<float> img;
    if (!h.render({{{}, material}}, img)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(close(Harness::at(img, 16, 16), {1 / (2 + 4 / 128.0f), 4.0f / 6, 1.0f / 32}, 1e-3f, "GGX peak, gain and Schlick"));
}

JAGE_TEST(shadergraphrender, gather_tests_both_sides_of_the_plane_and_backs_up_from_solid) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "gather ray tests")) return;
    const auto m = jage_graph_probe(h, "GatherRays", R"(
        float3 n = float3(1,0,0);
        float3 ray = normalize(float3(-0.2,0,1));
        float3 last = PositionWS + n * 0.01;
        bool front = jage_gi_front(n, ray, last - PositionWS, last - PositionWS, 2, 0.01);
        bool away = jage_gi_front(n, -ray, last - PositionWS, last - PositionWS, 2, 0.01);
        bool behind = jage_gi_front(n, ray, PositionWS - last, PositionWS - last, 2, 0.01);
        float voxel = 0.125;
        float3 wall = last + n * voxel;
        bool safe = true;
        for (int j = 0; j < 8; ++j) {
            float3 p = jage_gi_start(last - n * 0.3, float3(0,1,0), n, last, voxel, j);
            safe = safe && p.x <= last.x && p.x < wall.x && p.x >= last.x - 0.3;
        }
        Out = float3(front && !away ? 1 : 0, !behind ? 0.5 : 0, safe ? 0.25 : 0);
    )");
    std::vector<float> img;
    if (!h.render({{{}, m}}, img)) { JAGE_CHECK(false); return; }
    const auto p = Harness::at(img, kSize / 2, kSize / 2);
    JAGE_CHECK(close(p, {1, 0.5f, 0.25f}, 1e-3f, "front, back and solid"));
}

JAGE_TEST(shadergraphrender, only_a_box_in_the_traversed_segment_can_replace_a_field_sample) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "gather world length")) return;
    const auto m = jage_graph_probe(h, "GatherWorldLength", R"(
        float limit = jage_gi_box_limit(-2.0, 0.25);
        float hit = jage_gi_box_limit(0.5, 0.25);
        float sky = jage_gi_box_limit(-1.0, 0.25);
        Out = float3(limit, hit, sky < 0 ? 1 : 0);
    )");
    std::vector<float> img;
    if (!h.render({{{}, m}}, img)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(close(Harness::at(img, kSize / 2, kSize / 2), {0.25f, 0.5f, 1}, 1e-3f, "exhausted, hit and escaped"));
}

JAGE_TEST(shadergraphrender, capture_terms_reproduce_forward_fog_including_a_zone) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "gather fog terms")) return;
    const auto m = jage_graph_probe(h, "GatherFog", R"(
        float3 keep, add;
        float z = -sg_transform_world_to_view(PositionWS).z;
        fog_terms(z, PositionWS, keep, add);
        float3 source = float3(0.4,0.65,0.8);
        float3 error = abs(source * keep + add - mix_fog(source, z, PositionWS));
        Out = float3(max(error.x,max(error.y,error.z)) * 10000, keep.g, 1);
    )");
    float fog = 1;
    for (int mode = 1; mode <= 5; ++mode) {
        rn::Environment env;
        env.fog = true;
        env.fog_mode = mode == 1 ? rn::FogMode::Linear : mode == 2 ? rn::FogMode::Exponential : rn::FogMode::ExponentialSquared;
        env.fog_color = {0.6f, 0.45f, 0.1f, 1.0f};
        env.fog_end = 12;
        env.fog_density = 0.12f;
        rn::FrameOverride ov;
        if (mode >= 4) {
            ov.active = ov.fog = ov.fog_medium = true;
            ov.fog_air[3] = 0.04f;
            ov.fog_zone_base = 0.04f;
            ov.exposure_ev100 = h.ev100;
            if (mode == 5) {
                ov.fog_zone_count = 1;
                auto& zone = ov.fog_zones[0];
                zone.axis_x[3] = zone.axis_z[3] = zone.extent[0] = 2;
                zone.values[0] = 0.5f;
            }
        }
        h.renderer->set_frame_override(ov);
        std::vector<float> img;
        const bool ok = h.render({{{}, m}}, img, 0, false, false, false, &env);
        h.renderer->set_frame_override({});
        if (!ok) { JAGE_CHECK(false); return; }
        const auto p = Harness::at(img, kSize / 2, kSize / 2);
        std::printf("    fog %d error %.8f keep %.5f\n", mode, static_cast<double>(p[0]) * 0.0001, static_cast<double>(p[1]));
        JAGE_CHECK(p[2] > 0.9f && p[0] <= 0.1f && p[1] > 0 && p[1] < 1);
        if (mode == 4) fog = p[1];
        if (mode == 5) JAGE_CHECK(p[1] < fog);
    }
}

JAGE_TEST(shadergraphrender, positions_normals_transforms_and_screen_positions_follow_the_graphs_spaces) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement place{{0.3f, -0.2f, 0.0f}, 30, 4};
    std::vector<float> img;
    const int pixels[2][2] = {{12, 10}, {19, 21}};
    // Position node: world, object, view, absolute world
    struct Space { const char* space; };
    for (const char* space : {"world", "object", "view", "absolute_world"}) {
        G g;
        const std::string n = g.node("Position", setting("space", json::Value(space)));
        g.out(n, 0);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        for (const auto& p : pixels) {
            const V3 w = hit(p[0], p[1], place);
            V3 want = w;
            if (std::string(space) == "object") { const V3 local = rotate_y(sub(w, place.position), -place.yaw_degrees); want = {local[0] / place.size, local[1] / place.size, local[2]}; }
            if (std::string(space) == "view") want = {w[0], w[1], w[2] - kCameraZ};
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {want[0], want[1], want[2]}, 2e-3f, space));
        }
    }
    // Normal Vector: world, object, view, tangent
    for (const char* space : {"world", "object", "view", "tangent"}) {
        G g;
        g.out(g.node("NormalVector", setting("space", json::Value(space))), 0);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        const V3 world = rotate_y({0, 0, 1}, place.yaw_degrees);
        const V3 want = std::string(space) == "object" || std::string(space) == "tangent" ? V3{0, 0, 1} : world;
        JAGE_CHECK(close(Harness::at(img, 12, 10), {want[0], want[1], want[2]}, 2e-3f, space));
    }
    // Transform: object to world of the object position, world to view
    {
        G g;
        json::Object s; s.emplace_back("from", json::Value("object")); s.emplace_back("to", json::Value("world")); s.emplace_back("conversion", json::Value("position"));
        const std::string pos = g.node("Position", setting("space", json::Value("object"))), tr = g.node("Transform", json::Value(std::move(s)));
        g.link(pos, 0, tr, 0); g.out(tr, 1);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        const V3 w = hit(12, 10, place);
        JAGE_CHECK(close(Harness::at(img, 12, 10), {w[0], w[1], w[2]}, 2e-3f, "object to world"));
    }
    {
        G g;
        json::Object s; s.emplace_back("from", json::Value("world")); s.emplace_back("to", json::Value("view")); s.emplace_back("conversion", json::Value("position"));
        const std::string pos = g.node("Position", setting("space", json::Value("world"))), tr = g.node("Transform", json::Value(std::move(s)));
        g.link(pos, 0, tr, 0); g.out(tr, 1);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        const V3 w = hit(19, 21, place);
        JAGE_CHECK(close(Harness::at(img, 19, 21), {w[0], w[1], w[2] - kCameraZ}, 2e-3f, "world to view"));
    }
    {
        // the world normal into tangent space is the tangent-space normal (0, 0, 1)
        G g;
        json::Object s; s.emplace_back("from", json::Value("world")); s.emplace_back("to", json::Value("tangent")); s.emplace_back("conversion", json::Value("direction"));
        const std::string nrm = g.node("NormalVector", setting("space", json::Value("world"))), tr = g.node("Transform", json::Value(std::move(s)));
        g.link(nrm, 0, tr, 0); g.out(tr, 1);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {0, 0, 1}, 2e-3f, "world to tangent"));
    }
    // Transform world to screen equals Screen Position (Default); screen back to world is the world position
    {
        G g;
        json::Object s; s.emplace_back("from", json::Value("world")); s.emplace_back("to", json::Value("screen")); s.emplace_back("conversion", json::Value("position"));
        const std::string pos = g.node("Position", setting("space", json::Value("world"))), tr = g.node("Transform", json::Value(std::move(s)));
        g.link(pos, 0, tr, 0); g.out(tr, 1);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        for (const auto& p : pixels) { const auto uv = screen_uv(p[0], p[1]); JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {uv[0], uv[1]}, 2e-3f, "world to screen")); }
        G r;
        json::Object s1; s1.emplace_back("from", json::Value("world")); s1.emplace_back("to", json::Value("screen")); s1.emplace_back("conversion", json::Value("position"));
        json::Object s2; s2.emplace_back("from", json::Value("screen")); s2.emplace_back("to", json::Value("world")); s2.emplace_back("conversion", json::Value("position"));
        const std::string p0 = r.node("Position", setting("space", json::Value("world"))), a = r.node("Transform", json::Value(std::move(s1))), b = r.node("Transform", json::Value(std::move(s2)));
        r.link(p0, 0, a, 0); r.link(a, 1, b, 0); r.out(b, 1);
        JAGE_CHECK(h.render({{place, h.material(r.g)}}, img));
        for (const auto& p : pixels) { const V3 w = hit(p[0], p[1], place); JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {w[0], w[1], w[2]}, 4e-3f, "screen round trip")); }
    }
    // Screen Position modes
    for (const char* mode : {"default", "raw", "center", "tiled", "pixel"}) {
        G g;
        g.out(g.node("ScreenPosition", setting("mode", json::Value(mode))), 0);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        for (const auto& p : pixels) {
            const auto uv = screen_uv(p[0], p[1]);
            const V3 w = hit(p[0], p[1], place);
            const float cw = kCameraZ - w[2];  // the clip w: the view depth
            std::vector<float> want;
            const std::string m = mode;
            if (m == "default") want = {uv[0], uv[1], 0};
            else if (m == "raw") want = {uv[0] * cw, uv[1] * cw};
            else if (m == "center") want = {uv[0] * 2 - 1, uv[1] * 2 - 1, 0};
            else if (m == "tiled") { const float x = uv[0] * 2 - 1, y = uv[1] * 2 - 1; want = {x - std::floor(x), y - std::floor(y), 0}; }
            else want = {static_cast<float>(p[0]) + 0.5f, static_cast<float>(kSize - p[1]) - 0.5f, 0};
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), want, 2e-3f, mode));
        }
    }
    // a float2 mesh channel reads (u, v, 0, 1): the uv0's w
    {
        G g;
        const std::string uv = g.node("UV"), split = g.node("Split");
        g.link(uv, 0, split, 0); g.out(split, 4);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {1, 1, 1}, 1e-3f, "uv0.w"));
    }
    // the Object node's world bounds: the renderer's AABB of the rotated quad
    {
        G g;
        const std::string o = g.node("Object");
        g.out(o, 2);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        for (const float x : {-0.5f, 0.5f}) for (const float y : {-0.5f, 0.5f}) {
            const V3 c = rotate_y({x * place.size, y * place.size, 0}, place.yaw_degrees);
            for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], c[static_cast<std::size_t>(i)] + place.position[static_cast<std::size_t>(i)]); hi[i] = std::max(hi[i], c[static_cast<std::size_t>(i)] + place.position[static_cast<std::size_t>(i)]); }
        }
        JAGE_CHECK(close(Harness::at(img, 12, 10), {lo[0], lo[1], lo[2]}, 2e-3f, "bounds min"));
        G m;
        m.out(m.node("Object"), 3);
        JAGE_CHECK(h.render({{place, h.material(m.g)}}, img));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {hi[0], hi[1], hi[2]}, 2e-3f, "bounds max"));
    }
    // Time at the frame time 1.25 s
    {
        G g;
        const std::string t = g.node("Time"), comb = g.node("Combine");
        g.link(t, 0, comb, 0); g.link(t, 1, comb, 1); g.link(t, 2, comb, 2); g.out(comb, 5);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img, 1.25f));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {1.25f, std::sin(1.25f), std::cos(1.25f)}, 2e-3f, "time"));
    }
}

// The Camera node's position was absolute while World positions are relative to the render origin: 3072 m apart with the camera 3000 m out.
JAGE_TEST(shadergraphrender, the_camera_and_world_positions_share_one_frame_with_the_camera_3000_m_out) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement place{{0.3f, -0.2f, 0.0f}, 30, 4};
    std::vector<float> img;
    h.shift = {3000, 0, 0};
    const V3 cam{0, 0, kCameraZ};
    // the distance from the Camera node's position to the World position, the View Vector's length, the Absolute World position's x
    G d;
    const std::string camera = d.node("Camera"), world = d.node("Position", setting("space", json::Value("world"))), distance = d.node("Distance");
    d.link(camera, 0, distance, 0); d.link(world, 0, distance, 1); d.out(distance, 2);
    G v;
    const std::string view = v.node("ViewVector", setting("space", json::Value("world"))), length = v.node("Length");
    v.link(view, 0, length, 0); v.out(length, 1);
    G a;
    const std::string absolute = a.node("Position", setting("space", json::Value("absolute_world"))), less = a.node("Subtract");
    a.link(absolute, 0, less, 0); a.set(less, 1, arr({3000, 0, 0, 0})); a.out(less, 2);
    const std::uint32_t md = h.material(d.g), mv = h.material(v.g), ma = h.material(a.g);
    const int pixels[2][2] = {{12, 10}, {19, 21}};
    JAGE_CHECK(h.render({{place, md}}, img));
    { const V3 w = sub(hit(12, 10, place), cam); std::printf("    camera 3000 m out, render origin %.0f m: camera distance %.4f m at pixel 12,10, analytic %.4f m\n", static_cast<double>(h.renderer->render_origin().x), static_cast<double>(Harness::at(img, 12, 10)[0]), static_cast<double>(std::sqrt(dot(w, w)))); }
    JAGE_CHECK(h.renderer->render_origin().x == 3072);
    for (const auto& p : pixels) { const V3 w = sub(hit(p[0], p[1], place), cam); const float want = std::sqrt(dot(w, w)); JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {want}, 2e-3f, "camera distance")); }
    JAGE_CHECK(h.render({{place, mv}}, img));
    for (const auto& p : pixels) { const V3 w = sub(hit(p[0], p[1], place), cam); const float want = std::sqrt(dot(w, w)); JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {want}, 2e-3f, "view vector length")); }
    JAGE_CHECK(h.render({{place, ma}}, img));
    for (const auto& p : pixels) { const V3 w = hit(p[0], p[1], place); JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {w[0], w[1], w[2]}, 2e-3f, "absolute world less 3000 m")); }
    h.shift = {0, 0, 0};
}

JAGE_TEST(shadergraphrender, scene_depth_and_colour_read_the_copies_upright) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    // an opaque red quad over the top half only (z = -2), the transparent graph quad over everything (z = 0)
    const Placement top{{0, 2.5f, -2}, 0, 5};
    const std::uint32_t red = h.plain(1, 0, 0);
    auto transparent = [&](const std::string& kind, json::Value s, int port) {
        G g;
        std::string error;
        JAGE_CHECK(sg::set_target(g.g, "surface", json::Value("transparent"), error));
        g.out(g.node(kind, std::move(s)), port);
        return h.material(g.g);
    };
    std::vector<float> img;
    // Both camera copies follow the explicit flags, including on GL's low shader profile.
    const std::uint32_t depth = transparent("SceneDepth", setting("mode", json::Value("eye")), 1);
    JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, depth}}, img, 1.25f, true, false));
    // a top-half pixel sees the red quad at eye depth 7, a bottom-half pixel the far plane (1000)
    JAGE_CHECK(close(Harness::at(img, 16, 3), {7.0f}, 2e-3f, "scene depth (top)"));
    JAGE_CHECK(close(Harness::at(img, 16, 28), {1000}, 2e-2f, "scene depth (bottom)"));
    // raw: the non-reversed device depth of eye depth 7 (near 0.1, far 1000); linear01: eye / far
    {
        const float n = 0.1f, f = 1000.0f, raw = f / (f - n) - f * n / ((f - n) * 7.0f);
        JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, transparent("SceneDepth", setting("mode", json::Value("raw")), 1)}}, img, 1.25f, true, false));
        JAGE_CHECK(close(Harness::at(img, 16, 3), {raw}, 1e-3f, "scene depth raw (the RGBA16F target: 1 / 2048 near 1)"));
        JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, transparent("SceneDepth", setting("mode", json::Value("linear01")), 1)}}, img, 1.25f, true, false));
        JAGE_CHECK(close(Harness::at(img, 16, 3), {7.0f / f}, 2e-3f, "scene depth linear01"));
    }
    const std::uint32_t difference = transparent("SceneDepthDifference", setting("mode", json::Value("raw")), 0);
    const auto sample = [&](std::uint32_t material, bool ortho, float expected, float tolerance, const char* label) {
        JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, material}}, img, 1.25f, true, false,
                            false, nullptr, 1, nullptr, 0.0f, nullptr, kSize, ortho));
        JAGE_CHECK(close(Harness::at(img, 16, 3), {expected}, tolerance, label));
    };
    constexpr float near_m = 0.1f, far_m = 1000.0f, span = far_m - near_m;
    sample(difference, false, near_m * far_m / span * (1.0f / 5.0f - 1.0f / 7.0f), 1e-5f, "perspective raw difference");
    sample(depth, true, 7.0f, 2e-3f, "orthographic eye");
    sample(transparent("SceneDepth", setting("mode", json::Value("raw")), 1), true, (7.0f - near_m) / span, 1e-5f, "orthographic raw");
    sample(transparent("SceneDepth", setting("mode", json::Value("linear01")), 1), true, 7.0f / far_m, 1e-5f, "orthographic linear01");
    sample(difference, true, 2.0f / span, 1e-5f, "orthographic raw difference");
    const std::uint32_t colour = transparent("SceneColor", json::Value(json::Object{}), 1);
    JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, colour}}, img, 1.25f, false, true));
    JAGE_CHECK(close(Harness::at(img, 16, 3), {1.0f, 0, 0}, 2e-3f, "scene colour (top)"));
    JAGE_CHECK(close(Harness::at(img, 16, 28), {0, 0, 0}, 2e-3f, "scene colour (bottom)"));
}

JAGE_TEST(shadergraphrender, deck_tier_graph_reads_camera_copies_on_every_backend) {
    std::unique_ptr<jage::rhi::Device> probe = jage::test::try_create_native_device("deck-copy-probe", true);
    if (!jage::test::require_graphics_device(probe != nullptr, "deck shader graph rendering")) return;
    const bool low_profile = rn::runs_low_profile(probe->capabilities().backend);
    probe.reset();
    const std::string previous = jage::shaders::default_profile();
    struct Restore { std::string profile; ~Restore() { jage::shaders::set_default_profile(profile); } } restore{previous};
    if (low_profile) jage::shaders::set_default_profile("low");
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "deck shader graph rendering")) return;

    json::Value project(json::Object{}), profile(json::Object{});
    rn::QualityRequest request;
    request.project_settings = &project;
    request.profile_settings = &profile;
    request.profile = "deck";
    const rn::QualityResolution deck = rn::resolve_quality(request);
    JAGE_CHECK(deck.issues.empty() && deck.tier == "deck" && deck.settings.low_forms && deck.settings.requires_depth_texture && deck.settings.requires_opaque_texture);
    JAGE_CHECK(std::fabs(deck.settings.render_scale - 0.75f) < 1e-6f);

    const Placement top{{0, 2.5f, -2}, 0, 5};
    const std::uint32_t red = h.plain(1, 0, 0);
    std::string error;
    G depth_graph;
    JAGE_CHECK(sg::set_target(depth_graph.g, "surface", json::Value("transparent"), error));
    depth_graph.out(depth_graph.node("SceneDepth", setting("mode", json::Value("eye"))), 1);
    const std::uint32_t depth = h.material(depth_graph.g);
    G colour_graph;
    JAGE_CHECK(sg::set_target(colour_graph.g, "surface", json::Value("transparent"), error));
    colour_graph.out(colour_graph.node("SceneColor"), 1);
    const std::uint32_t colour = h.material(colour_graph.g);
    std::vector<float> depth_image, colour_image;
    std::vector<std::string> particle_warnings;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous_sink = jage::core::diagnostic_sink(&previous_user);
    struct WarningCapture {
        std::vector<std::string>* warnings;
        jage::core::DiagnosticSink previous;
        void* previous_user;
    } warning_capture{&particle_warnings, previous_sink, previous_user};
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& diagnostic, void* user) {
        auto* capture = static_cast<WarningCapture*>(user);
        if (diagnostic.severity == jage::core::Severity::Warning &&
            diagnostic.message.find("low-profile particle shaders") != std::string::npos)
            capture->warnings->emplace_back(diagnostic.message);
        if (capture->previous != nullptr) capture->previous(diagnostic, capture->previous_user);
    }, &warning_capture);
    const auto scene = [&](std::uint32_t graph, std::vector<float>& pixels) {
        return h.render({{top, red}, {{{0, 0, 0}, 0, 8}, graph}}, pixels, 1.25f, false, false, false, nullptr, 1, nullptr, 0, &deck.settings);
    };
    const bool depth_rendered = scene(depth, depth_image);
    const bool depth_copy = h.renderer->stats().depth_texture && !h.renderer->stats().opaque_texture && h.renderer->stats().forward_split;
    const bool colour_rendered = scene(colour, colour_image);
    jage::core::set_diagnostic_sink(previous_sink, previous_user);
    JAGE_CHECK(depth_rendered && colour_rendered);
    JAGE_CHECK(particle_warnings.empty());
    JAGE_CHECK(depth_copy);
    JAGE_CHECK(close(Harness::at(depth_image, 16, 3), {7.0f}, 2e-2f, "deck depth over seabed"));
    JAGE_CHECK(!h.renderer->stats().depth_texture && h.renderer->stats().opaque_texture && h.renderer->stats().forward_split);
    JAGE_CHECK(close(Harness::at(colour_image, 16, 3), {1, 0, 0}, 2e-2f, "deck opaque colour"));

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize) * kSize * 8);
    for (int y = 0; y < kSize; ++y) for (int x = 0; x < kSize; ++x) {
        const std::size_t left = (static_cast<std::size_t>(y) * kSize * 2 + static_cast<std::size_t>(x)) * 4;
        const std::size_t right = left + static_cast<std::size_t>(kSize) * 4;
        const float eye = Harness::at(depth_image, x, y)[0];
        const float tint = 1.0f - std::clamp(eye / 1000.0f, 0.0f, 1.0f);
        pixels[left] = pixels[left + 1] = pixels[left + 2] = static_cast<std::uint8_t>(std::lround(tint * 255.0f));
        const auto colour_pixel = Harness::at(colour_image, x, y);
        for (int channel = 0; channel < 3; ++channel)
            pixels[right + static_cast<std::size_t>(channel)] = static_cast<std::uint8_t>(std::lround(std::clamp(colour_pixel[static_cast<std::size_t>(channel)], 0.0f, 1.0f) * 255.0f));
        pixels[left + 3] = pixels[right + 3] = 255;
    }
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/shadergraph-deck-copies" +
                             std::string(jage::rhi::reference_suffix(h.dev->capabilities().backend)) + ".rgba";
    if (h.dev->capabilities().backend == jage::rhi::Backend::Metal) {
        std::vector<std::uint8_t> reference;
        if (jage::test::load_reference(file, pixels, reference, true)) {
            const std::size_t off = jage::rhi::compare_reference(pixels, reference, 4);
            if (off != 0) jage::test::keep_actual(file, pixels);
            JAGE_CHECK(off == 0);
        }
    }

    json::Value empty(json::Object{});
    request.project_settings = &empty;
    request.profile_settings = nullptr;
    request.profile = "low";
    const rn::QualityResolution low = rn::resolve_quality(request);
    JAGE_CHECK(low.issues.empty() && low.tier == "low" && !low.settings.requires_depth_texture && !low.settings.requires_opaque_texture);
    JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, depth}}, depth_image, 1.25f, false, false, false, nullptr, 1, nullptr, 0, &low.settings));
    JAGE_CHECK(!h.renderer->stats().depth_texture && !h.renderer->stats().opaque_texture && !h.renderer->stats().forward_split);
    JAGE_CHECK(close(Harness::at(depth_image, 16, 3), {1000.0f}, 2e-2f, "default low depth fallback"));
    JAGE_CHECK(h.render({{top, red}, {{{0, 0, 0}, 0, 8}, colour}}, colour_image, 1.25f, false, false, false, nullptr, 1, nullptr, 0, &low.settings));
    JAGE_CHECK(!h.renderer->stats().depth_texture && !h.renderer->stats().opaque_texture && !h.renderer->stats().forward_split);
    JAGE_CHECK(close(Harness::at(colour_image, 16, 3), {0, 0, 0}, 2e-2f, "default low colour fallback"));
}

// At EV100 14 (pre-exposure 2) Scene Color reads the scene in scene units, so a graph forwarding it shows the background once,
// and an Unlit graph blending Multiply stays a dimensionless factor.
JAGE_TEST(shadergraphrender, scene_colour_and_a_multiply_graph_take_the_exposure_once) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement top{{0, 2.5f, -2}, 0, 5};
    const std::uint32_t red = h.plain(0.25f, 0, 0);
    std::string error;
    G forward;
    JAGE_CHECK(sg::set_target(forward.g, "surface", json::Value("transparent"), error));
    forward.out(forward.node("SceneColor", json::Value(json::Object{})), 1);
    const std::uint32_t colour = h.material(forward.g);
    G factor;
    JAGE_CHECK(sg::set_target(factor.g, "surface", json::Value("transparent"), error) && sg::set_target(factor.g, "alpha_mode", json::Value("multiply"), error));
    const std::string grey = factor.node("Vector3");
    factor.set(grey, 1, arr({0.5f})); factor.set(grey, 2, arr({0.5f})); factor.set(grey, 3, arr({0.5f}));
    factor.out(grey, 0);
    const std::uint32_t multiply = h.material(factor.g);
    h.ev100 = 14;
    std::vector<float> img, mul;
    const bool rendered = h.render({{top, red}, {{{0, 0, 0}, 0, 8}, colour}}, img, 1.25f, false, true) && h.render({{top, red}, {{{0, 0, 0}, 0, 8}, multiply}}, mul);
    h.ev100 = 15;
    JAGE_CHECK(rendered);
    JAGE_CHECK(close(Harness::at(img, 16, 3), {0.5f, 0, 0}, 2e-3f, "scene colour forwarded at EV100 14"));
    JAGE_CHECK(close(Harness::at(mul, 16, 3), {0.25f, 0, 0}, 2e-3f, "a Multiply graph of 0.5 over the exposed 0.5"));
    // a lit Multiply graph: its lit colour is the factor, so the frame behind doubles from EV100 15 to 14 and the factor holds
    G lit;
    lit.g = sg::new_graph("render-test-lit", sg::TargetMaterial::Lit);
    JAGE_CHECK(sg::set_target(lit.g, "render_face", json::Value("both"), error) && sg::set_target(lit.g, "surface", json::Value("transparent"), error) && sg::set_target(lit.g, "alpha_mode", json::Value("multiply"), error));
    const std::string white = lit.node("Vector3");
    lit.set(white, 1, arr({1.0f})); lit.set(white, 2, arr({1.0f})); lit.set(white, 3, arr({1.0f}));
    lit.out(white, 0);
    const std::uint32_t lit_multiply = h.material(lit.g);
    std::vector<float> at15, at14;
    const bool lit_rendered = h.render({{top, red}, {{{0, 0, 0}, 0, 8}, lit_multiply}}, at15, 1.25f, false, false, true);
    h.ev100 = 14;
    const bool lit_rendered14 = h.render({{top, red}, {{{0, 0, 0}, 0, 8}, lit_multiply}}, at14, 1.25f, false, false, true);
    h.ev100 = 15;
    JAGE_CHECK(lit_rendered && lit_rendered14);
    const float r15 = Harness::at(at15, 16, 3)[0], r14 = Harness::at(at14, 16, 3)[0];
    std::printf("    a lit Multiply graph over the red: %.4f at EV100 15, %.4f at 14\n", static_cast<double>(r15), static_cast<double>(r14));
    JAGE_CHECK(r15 > 0.005f && std::fabs(r14 / r15 - 2.0f) < 4e-3f);
}

JAGE_TEST(shadergraphrender, derivative_texture_and_parallax_nodes_match_their_closed_forms) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement place{{0, 0, 0}, 0, 4};
    std::vector<float> img;
    // Normal From Height (tangent): the height 0.5 * world x, a surface gradient along x
    {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("world"))), split = g.node("Split"), mul = g.node("Multiply"), nfh = g.node("NormalFromHeight", setting("space", json::Value("tangent")));
        g.link(pos, 0, split, 0); g.link(split, 1, mul, 0); g.set(mul, 1, arr({0.5f})); g.link(mul, 2, nfh, 0); g.set(nfh, 2, arr({1})); g.out(nfh, 1);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        const V3 n = norm({-0.5f, 0, 1});
        JAGE_CHECK(close(Harness::at(img, 12, 10), {n[0], n[1], n[2]}, 4e-3f, "normal from height"));
    }
    // Count the overlap of a pixel with the second half of a cycle on each axis.
    {
        G g;
        const std::string cb = g.node("Checkerboard");
        g.set(cb, 1, arr({1, 0, 0})); g.set(cb, 2, arr({0, 0, 1})); g.set(cb, 3, arr({1.3f, 1.3f})); g.out(cb, 4);
        JAGE_CHECK(h.render({{place, h.material(g.g)}}, img));
        for (const auto p : {std::array<int, 2>{12, 10}, std::array<int, 2>{19, 21}, std::array<int, 2>{9, 16}}) {
            const V3 w = hit(p[0], p[1], place);
            const float u = (w[0] + 2) / 4, v = (2 - w[1]) / 4;  // the quad's uv: (0, 0) at the top left
            const float pixel = 2 * std::tan(30 * kPi / 180) * kCameraZ / kSize / 4;  // uv per pixel
            const float x = (u + 0.5f) * 1.3f, y = (v + 0.5f) * 1.3f;
            const float span = pixel * 1.3f;
            const auto upper = [span](float centre) {
                const float lo = centre - span / 2, hi = centre + span / 2;
                float sum = 0;
                for (float cell = std::floor(lo); cell <= hi; cell += 1)
                    sum += std::max(0.0f, std::min(hi, cell + 1) - std::max(lo, cell + 0.5f));
                return sum / span;
            };
            const float a = upper(x), b = upper(y);
            const float alpha = a * b + (1 - a) * (1 - b);
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {1 - alpha, 0, alpha}, 1e-2f, "checkerboard"));
        }
    }
    // The default spacing is one texel. The next red sample steps from zero to one along U only.
    {
        h.images["sgr/steps"] = h.image({0, 0, 0, 255, 0, 0, 0, 255, 255, 0, 0, 255, 255, 0, 0, 255}, 4, 1);
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Steps", "_Steps", prop, error));
        const auto tex = g.node("Property", setting("property", json::Value(prop)));
        const auto uv = g.node("Vector2"), map = g.node("NormalFromTexture");
        g.set(uv, 1, arr({0.375f})); g.set(uv, 2, arr({0.5f}));
        g.link(uv, 0, map, 1); g.link(tex, 0, map, 0); g.set(map, 4, arr({1})); g.out(map, 5);
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_Steps", json::Value("sgr/steps")))}}, img));
        const V3 unit = norm({-1, 0, 1});
        JAGE_CHECK(close(Harness::at(img, 12, 10), {unit[0], 0, unit[2]}, 3e-3f, "normal from one texel"));
    }
    // Sample Texture 2D (normal): JAGE's RGB normal maps, the texel (191, 128, 255) unpacks to (0.498, 0.004, 1)
    {
        h.images["sgr/normal"] = h.image({191, 128, 255, 64}, 1, 1);
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Normal", "_Normal", prop, error));
        // through a Redirect: the texture still reaches a normal-map sample, so it uploads as linear data
        const std::string pn = g.node("Property", setting("property", json::Value(prop))), rd = g.node("Redirect"), s = g.node("SampleTexture2D", setting("type", json::Value("normal")));
        g.link(pn, 0, rd, 0); g.link(rd, 1, s, 1); g.out(s, 0);
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_Normal", json::Value("sgr/normal")))}}, img));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {191.0f / 255 * 2 - 1, 128.0f / 255 * 2 - 1, 1}, 3e-3f, "normal map"));
    }
    // Triplanar on a constant texture: the texel, whatever the blend
    {
        h.images["sgr/flat"] = h.image({51, 153, 102, 255}, 1, 1);
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Flat", "_Flat", prop, error));
        const std::string pn = g.node("Property", setting("property", json::Value(prop))), t = g.node("Triplanar");
        g.link(pn, 0, t, 1); g.out(t, 0);
        json::Object tex; tex.emplace_back("_Flat", setting("texture", json::Value("sgr/flat"))); tex.back().second.set("srgb", json::Value(false));
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), json::Value(std::move(tex)))}}, img));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {0.2f, 0.6f, 0.4f}, 3e-3f, "triplanar"));
    }
    // Parallax Occlusion Mapping on a constant height h: the march ends at h, offset (1 - h) * viewUV.xy / -viewUV.z
    {
        h.images["sgr/height"] = h.image({128, 128, 128, 255}, 1, 1);
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Height", "_Height", prop, error));
        const std::string pn = g.node("Property", setting("property", json::Value(prop))), pom = g.node("ParallaxOcclusionMapping");
        g.link(pn, 0, pom, 2); g.set(pom, 4, arr({50})); g.set(pom, 5, arr({8})); g.out(pom, 1);
        // the heightmap uploads as linear data because it feeds the POM's Heightmap (no "srgb" in the material)
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_Height", json::Value("sgr/height")))}}, img));
        for (const auto p : {std::array<int, 2>{12, 10}, std::array<int, 2>{19, 21}}) {
            const V3 w = hit(p[0], p[1], place);
            const V3 view = norm(sub({0, 0, kCameraZ}, w));  // tangent (1, 0, 0), bitangent (0, 1, 0), normal (0, 0, 1)
            const float height = 128.0f / 255, max_height = 50 * 0.01f;
            // Physical texture axes are object X and Z, with inverse scales one quarter and one.
            const V3 vd = {view[0] * 0.25f, view[1] * 1.0f, view[2] * 1.0f};
            const V3 vuv = norm({vd[0] * max_height, vd[1] * max_height, vd[2]});
            const float u = (w[0] + 2) / 4, v = (2 - w[1]) / 4;
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {u + (1 - height) * vuv[0] / -vuv[2], v + (1 - height) * vuv[1] / -vuv[2]}, 3e-3f, "parallax occlusion"));
        }
    }
    // Parallax Mapping on a white heightmap: one step of (a / 2) d.xy / (d.z + bias); JAGE's bias 1, converted graphs 0.42
    {
        h.images["sgr/white-height"] = h.image({255, 255, 255, 255}, 1, 1);
        for (const float bias : {1.0f, 0.42f}) {
            G g;
            std::string prop, error;
            JAGE_CHECK(sg::add_property(g.g, "texture2d", "Height", "_Height", prop, error));
            const std::string pn = g.node("Property", setting("property", json::Value(prop))), pm = g.node("ParallaxMapping", bias == 1.0f ? json::Value(json::Object{}) : setting("bias", json::Value(0.42)));
            g.link(pn, 0, pm, 1); g.set(pm, 3, arr({10})); g.out(pm, 0);
            JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_Height", json::Value("sgr/white-height")))}}, img));
            for (const auto p : {std::array<int, 2>{12, 10}, std::array<int, 2>{19, 21}}) {
                const V3 w = hit(p[0], p[1], place);
                const V3 d = norm(sub({0, 0, kCameraZ}, w));  // tangent (1, 0, 0), bitangent (0, 1, 0), normal (0, 0, 1)
                const float step = 0.1f / 2 / (d[2] + bias), u = (w[0] + 2) / 4, v = (2 - w[1]) / 4;
                JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {u + step * d[0], v + step * d[1]}, 3e-3f, bias == 1.0f ? "parallax mapping, bias 1" : "parallax mapping, bias 0.42"));
            }
        }
    }
    // MirrorOnce (rhi::AddressMode::MirrorOnce): u = 1.75 clamps to the last texel; Mirror reads the first
    {
        h.images["sgr/bw"] = h.image({0, 0, 0, 255, 255, 255, 255, 255}, 2, 1);
        for (const char* wrap : {"mirror_once", "mirror", "clamp", "repeat"}) {
            G g;
            std::string prop, error;
            JAGE_CHECK(sg::add_property(g.g, "texture2d", "BW", "_BW", prop, error));
            json::Object ss; ss.emplace_back("filter", json::Value("point")); ss.emplace_back("wrap", json::Value(wrap));
            const std::string pn = g.node("Property", setting("property", json::Value(prop))), smp = g.node("SamplerState", json::Value(std::move(ss))), s = g.node("SampleTexture2D");
            std::string uv_prop;
            JAGE_CHECK(sg::add_property(g.g, "vector2", "UV", "_MirrorUV", uv_prop, error));
            const std::string uv = g.node("Property", setting("property", json::Value(uv_prop)));
            g.link(pn, 0, s, 1); g.link(smp, 0, s, 3); g.link(uv, 0, s, 2); g.out(s, 0);
            json::Object tex; tex.emplace_back("_BW", setting("texture", json::Value("sgr/bw"))); tex.back().second.set("srgb", json::Value(false));
            const std::uint32_t surface = h.material(g.g, setting("_MirrorUV", arr({1.75f, 0.5f})), json::Value(std::move(tex)));
            JAGE_CHECK(h.render({{place, surface}}, img));
            const float want = std::string(wrap) == "mirror" ? 0.0f : 1.0f;
            JAGE_CHECK(close(Harness::at(img, 12, 10), {want, want, want}, 2e-3f, wrap));
            if (std::string_view(wrap) == "mirror") {
                G tint;
                std::string color;
                JAGE_CHECK(sg::add_property(tint.g, "color", "Tint", "_Tint", color, error));
                tint.out(tint.node("Property", setting("property", json::Value(color))), 0);
                const std::uint64_t block = h.renderer->create_property_block();
                h.renderer->property_block(block)->set_color("_Tint", {0, 1, 0, 1});
                Harness::Object second{Placement{{1, 0, 0.1f}, 0, 0.75f}, h.material(tint.g)};
                second.block = block;
                JAGE_CHECK(h.render({{place, surface}, second}, img));
                JAGE_CHECK(close(Harness::at(img, 12, 10), {0, 0, 0}, 2e-3f, "mirror with a value override"));
                Harness::Object overridden{place, surface};
                overridden.block = block;
                h.renderer->property_block(block)->clear();
                h.renderer->property_block(block)->set_vector("_MirrorUV", {-0.75f, 0.5f, 0, 0});
                JAGE_CHECK(h.render({overridden}, img));
                JAGE_CHECK(close(Harness::at(img, 12, 10), {1, 1, 1}, 2e-3f, "mirror on the overridden material"));
                JAGE_CHECK(h.renderer->destroy_property_block(block));
            }
        }
    }
}

// The texture of a parallax or triplanar node, set on the node itself or left empty: each graph draws its closed form
JAGE_TEST(shadergraphrender, parallax_and_triplanar_nodes_draw_with_their_own_texture_and_with_none) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement place{{0, 0, 0}, 0, 4};
    h.images["sgr/own-black"] = h.image({0, 0, 0, 255}, 1, 1);
    h.images["sgr/own-white"] = h.image({255, 255, 255, 255}, 1, 1);
    h.images["sgr/own-magenta"] = h.image({255, 0, 255, 255}, 1, 1);
    h.images["sgr/own-normal"] = h.image({191, 128, 255, 255}, 1, 1);
    std::vector<float> img;
    const auto draw = [&](const char* kind, int port, const char* texture, const char* type, std::initializer_list<std::pair<int, float>> values) {
        G g;
        const std::string n = g.node(kind, type != nullptr ? setting("type", json::Value(type)) : json::Value(json::Object{}));
        if (texture != nullptr) g.set(n, port, json::Value(texture));
        for (const auto& [slot, value] : values) g.set(n, slot, arr({value}));
        g.out(n, std::string_view(kind) == "ParallaxOcclusionMapping" ? 1 : 0);
        return h.render({{place, h.material(g.g)}}, img);
    };
    for (const bool own : {true, false}) {
        const char* const what = own ? "set on the node" : "left empty";
        // an empty height map is white for one parallax step and black for the march
        const float step_height = own ? 0.0f : 1.0f, march_height = own ? 1.0f : 0.0f;
        JAGE_CHECK(draw("ParallaxMapping", 1, own ? "sgr/own-black" : nullptr, nullptr, {{3, 10.0f}}));
        for (const auto p : {std::array<int, 2>{12, 10}, std::array<int, 2>{19, 21}}) {
            const V3 w = hit(p[0], p[1], place), d = norm(sub({0, 0, kCameraZ}, w));
            const float step = 0.1f * (step_height - 0.5f) / (d[2] + 1), u = (w[0] + 2) / 4, v = (2 - w[1]) / 4;
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {u + step * d[0], v + step * d[1]}, 3e-3f, what));
        }
        JAGE_CHECK(draw("ParallaxOcclusionMapping", 2, own ? "sgr/own-white" : nullptr, nullptr, {{4, 50.0f}, {5, 8.0f}}));
        for (const auto p : {std::array<int, 2>{12, 10}, std::array<int, 2>{19, 21}}) {
            const V3 w = hit(p[0], p[1], place), d = norm(sub({0, 0, kCameraZ}, w));
            const float depth = (1 - march_height) * 0.5f / d[2], u = (w[0] + 2) / 4, v = (2 - w[1]) / 4;
            JAGE_CHECK(close(Harness::at(img, p[0], p[1]), {u - depth * d[0] * 0.25f, v - depth * d[1]}, 3e-3f, what));
        }
        JAGE_CHECK(draw("Triplanar", 1, own ? "sgr/own-magenta" : nullptr, nullptr, {}));
        JAGE_CHECK(close(Harness::at(img, 12, 10), {1, own ? 0.0f : 1.0f, 1}, 3e-3f, what));
        JAGE_CHECK(draw("Triplanar", 1, own ? "sgr/own-normal" : nullptr, "normal", {}));
        const V3 bump = own ? norm({191.0f / 255 * 2 - 1, 128.0f / 255 * 2 - 1, 1}) : V3{0, 0, 1};
        JAGE_CHECK(close(Harness::at(img, 12, 10), {bump[0], bump[1], bump[2]}, 6e-3f, what));
    }
}

JAGE_TEST(shadergraphrender, a_graph_first_drawn_in_play_builds_its_stages_and_depth_form_on_the_worker) {
    namespace p = jage::platform;
    namespace r = jage::rhi;
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    h.targets = rn::ForwardTargets::Depth;
    JAGE_CHECK(h.render({}, img));
    G g;
    const auto color = g.node("Vector3");
    g.set(color, 1, arr({0.75f}));
    g.out(color, 0);
    const auto m = h.material(g.g);
    h.renderer->set_threaded_pipelines(true, 0, 20'000'000);
    const auto self = p::current_thread_id();
    r::note_objects(true);
    (void)r::take_noted_objects();
    const auto draw = [&] {
        JAGE_CHECK(h.render({{{}, m}}, img));
        return Harness::at(img, 16, 16)[0];
    };
    const float waiting = draw();
    float drawn = waiting;
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && drawn < 0.7f;) {
        p::sleep_ns(5'000'000);
        drawn = draw();
    }
    std::size_t on_frame = 0, shaders = 0, pipelines = 0;
    for (const auto& o : r::take_noted_objects()) {
        if (o.kind != "shader" && o.kind != "pipeline") continue;
        if (o.thread == self) {
            ++on_frame;
            std::printf("    on frame: %s %s\n", o.kind.c_str(), o.name.c_str());
        } else if (o.kind == "shader") ++shaders;
        else ++pipelines;
    }
    r::note_objects(false);
    std::printf("    late graph: %.3f to %.3f, %zu objects on frame, %zu shaders and %zu pipelines on worker\n",
                static_cast<double>(waiting), static_cast<double>(drawn), on_frame, shaders, pipelines);
    JAGE_CHECK(waiting < 0.1f && std::abs(drawn - 0.75f) < 0.002f);
    JAGE_CHECK(on_frame == 0 && shaders > 0 && pipelines > 0);
    JAGE_CHECK(h.renderer->threaded_stages_made() == 1);
}

// Where somebody plays, a graph's stages are there before their uniformity checks, which wait while a program is asked for and then fill the cache.
JAGE_TEST(shadergraphrender, a_graph_drawn_in_play_is_there_before_its_checks) {
    namespace p = jage::platform;
    namespace sh = jage::shaders;
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    JAGE_CHECK(h.render({}, img));
    while (sh::run_later_checks()) {}
    const auto graph = [&](float blue) {
        G g;
        const auto color = g.node("Vector3");
        g.set(color, 1, arr({0.75f}));
        g.set(color, 3, arr({blue}));
        g.out(color, 0);
        return h.material(g.g);
    };
    const std::string saved = sh::cache_directory();
    const jage::test::TempDir cache("renderer-later-checks");
    sh::set_cache_directory(cache.path());
    const auto first = graph(0.3f), second = graph(0.6f);
    const auto stored = [&] {
        std::vector<p::FileInfo> files;
        return p::list_directory(cache.path(), files) ? std::ranges::count_if(files, [](const p::FileInfo& f) { return f.name.ends_with(".bin"); }) : 0;
    };
    h.renderer->set_checks_follow(true);
    h.renderer->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    const auto draw = [&] { JAGE_CHECK(h.render({{Placement{{-1, 0, 0}, 0, 0.5f}, first}, {Placement{{1, 0, 0}, 0, 0.5f}, second}}, img)); };
    draw();
    JAGE_CHECK(h.renderer->threaded_jobs_asked() >= 2);
    while (h.renderer->threaded_stages_made() == 0 && h.renderer->step_threaded_pipelines()) {}
    // one graph's stages are made and the other's are asked for: the checks wait
    const std::size_t wait = sh::later_checks();
    const auto before = stored();
    const bool checked_first = jage::rhi::shader_target(*h.dev) == sh::Target::Spirv;
    std::printf("    behind the first graph: %zu checks wait, %td entries stored\n", wait, before);
    JAGE_CHECK(h.renderer->threaded_stages_made() == 1 && (checked_first ? wait == 0 : wait > 0));
    for (bool more = true; more;) {
        draw();
        more = h.renderer->step_threaded_pipelines();
    }
    draw();
    JAGE_CHECK(h.renderer->threaded_stages_made() == 2);
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && sh::later_checks() != 0;) p::sleep_ns(1'000'000);
    h.renderer->set_threaded_pipelines(false);  // ends the lane behind the check it is at
    std::printf("    behind the picture: %td entries stored\n", stored());
    JAGE_CHECK(sh::later_checks() == 0 && stored() > before && stored() >= before + static_cast<std::ptrdiff_t>(wait));
    sh::set_cache_directory(saved);
}

// While a picture waits, two materials asked for together are made on two lanes; else one after the other.
JAGE_TEST(shadergraphrender, two_graphs_a_waiting_picture_asks_for_are_made_side_by_side) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    JAGE_CHECK(h.render({}, img));
    float blue = 0.05f;
    const auto graph = [&] {
        G g;
        const auto color = g.node("Vector3");
        g.set(color, 1, arr({0.75f}));
        g.set(color, 3, arr({blue += 0.15f}));
        g.out(color, 0);
        return h.material(g.g);
    };
    for (const bool waits : {false, true}) {
        const auto first = graph(), second = graph();
        h.renderer->set_picture_waits(waits);
        h.renderer->set_threaded_pipelines(true, 0, 200'000'000);  // each request rests on its lane first, so two lanes meet
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && h.renderer->threaded_stages_made() < 2;)
            JAGE_CHECK(h.render({{Placement{{-1, 0, 0}, 0, 0.5f}, first}, {Placement{{1, 0, 0}, 0, 0.5f}, second}}, img));
        const std::uint64_t made = h.renderer->threaded_stages_made();
        const std::uint32_t at_once = h.renderer->threaded_most_at_once();
        std::printf("    %s: %llu graphs' stages made, at most %u requests at one time\n", waits ? "a picture waits" : "no picture waits", static_cast<unsigned long long>(made), at_once);
        JAGE_CHECK(made >= 2 && (waits ? at_once >= 2 || jage::platform::hardware_threads() < 4 : at_once == 1));
        h.renderer->set_threaded_pipelines(false);
    }
    h.renderer->set_picture_waits(false);
}

// A picture nobody watches being made waits for all its programs: they are made side by side, and it is the same picture, its broken graph drawn as lit.slang too.
JAGE_TEST(shadergraphrender, a_picture_that_waits_has_its_programs_made_side_by_side) {
    namespace sh = jage::shaders;
    const std::string saved = sh::cache_directory();
    std::array<std::vector<float>, 2> images;
    std::array<std::uint32_t, 2> most{};
    for (const bool side : {false, true}) {
        const jage::test::TempDir cache("renderer-side-by-side");  // each compiles all of it
        sh::set_cache_directory(cache.path());
        Harness h;
        if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) { sh::set_cache_directory(saved); return; }
        h.renderer->set_side_by_side(side);
        std::vector<Harness::Object> objects;
        const auto place = [&](std::uint32_t material) {
            const auto n = static_cast<float>(objects.size());
            objects.push_back({Placement{{-2.0f + std::fmod(n, 4.0f) * 1.3f, n < 4 ? 1.0f : -1.0f, 0}, 0, 1.0f}, material});
        };
        for (int i = 0; i < 6; ++i) {
            G g;
            const auto color = g.node("Vector3");
            g.set(color, 1, arr({0.1f + 0.12f * static_cast<float>(i)}));
            g.set(color, 2, arr({0.8f - 0.1f * static_cast<float>(i)}));
            g.out(color, 0);
            place(h.material(g.g));
        }
        place(h.plain(0.9f, 0.2f, 0.1f));
        place(jage_graph_probe(h, "SideBySideBroken", "Out = nothing_of_this_name;"));
        const auto from = jage::platform::monotonic_ns();
        JAGE_CHECK(h.render(objects, images[side ? 1 : 0], 1.25f, false, false, true));
        most[side ? 1 : 0] = h.renderer->side_by_side_most();
        std::printf("    %s: %.2f s, at most %u at one time\n", side ? "side by side" : "one after the other", static_cast<double>(jage::platform::monotonic_ns() - from) * 1e-9, most[side ? 1 : 0]);
        const auto broken = Harness::at(images[side ? 1 : 0], 28, 22);
        std::printf("    the broken graph's quad: %.3f %.3f %.3f\n", static_cast<double>(broken[0]), static_cast<double>(broken[1]), static_cast<double>(broken[2]));
    }
    sh::set_cache_directory(saved);
    JAGE_CHECK(!images[0].empty() && images[0] == images[1]);
    JAGE_CHECK(most[0] == 0 && (most[1] >= 2 || jage::platform::hardware_threads() < 4));
}

// Side by side makes what the picture draws and nothing more: a graph whose material nothing draws is not made ahead.
JAGE_TEST(shadergraphrender, a_picture_that_waits_makes_no_graph_nothing_draws) {
    namespace r = jage::rhi;
    std::array<std::size_t, 2> made{};
    for (const bool side : {false, true}) {
        Harness h;
        if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
        h.renderer->set_side_by_side(side);
        std::vector<std::uint32_t> materials;
        for (int i = 0; i < 5; ++i) {
            G g;
            const auto color = g.node("Vector3");
            g.set(color, 1, arr({0.15f + 0.1f * static_cast<float>(i)}));
            g.set(color, 2, arr({0.35f}));
            g.out(color, 0);
            materials.push_back(h.material(g.g));
        }
        r::note_objects(true);
        (void)r::take_noted_objects();
        std::vector<float> img;
        JAGE_CHECK(h.render({{Placement{{-1, 0, 0}, 0, 0.5f}, materials[0]}, {Placement{{1, 0, 0}, 0, 0.5f}, materials[1]}}, img));
        for (const r::NotedObject& o : r::take_noted_objects()) made[side ? 1 : 0] += o.kind == "shader" ? 1u : 0u;
        r::note_objects(false);
        JAGE_CHECK(side == (h.renderer->side_by_side_most() > 0));
    }
    std::printf("    shader objects, two of five graphs drawn: %zu one after the other, %zu side by side\n", made[0], made[1]);
    JAGE_CHECK(made[0] > 0 && made[1] == made[0]);
}

// Every pass of the test scene: what its materials draw with is made on the lanes, none of it on the picture's own thread.
JAGE_TEST(shadergraphrender, a_picture_that_waits_makes_no_materials_program_itself) {
    namespace r = jage::rhi;
    const std::unique_ptr<r::Device> dev = jage::test::try_create_native_device("side-by-side", true);
    if (!jage::test::require_graphics_device(dev, "the test scene")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::RenderSettings settings;
    settings.width = 160;
    settings.height = 90;
    settings.scene_clipmap = rn::SceneClipmapTier::Off;
    std::array<std::vector<std::uint8_t>, 2> images;
    std::array<std::size_t, 2> own{}, others{};
    for (const bool side : {false, true}) {
        const std::size_t at = side ? 1 : 0;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        renderer.set_side_by_side(side);
        jage::ecs::World world;
        rn::TestScene scene;
        JAGE_CHECK(rn::build_test_scene(renderer, world, scene, error));
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(renderer.render_to_image(world, settings, images[at], error));
        for (const r::NotedObject& o : r::take_noted_objects()) {
            if (o.kind != "pipeline" || (!o.cause.starts_with("material ") && !o.cause.starts_with("shadow") && !o.cause.starts_with("depth normals of"))) continue;
            ++(o.thread == jage::platform::current_thread_id() ? own : others)[at];
            if (side && o.thread == jage::platform::current_thread_id()) std::printf("    on the picture's thread: %s, %s\n", o.name.c_str(), o.cause.c_str());
        }
        r::note_objects(false);
        world.destroy_all();
    }
    std::printf("    pipelines of materials: %zu on the picture's thread; side by side %zu there and %zu on the lanes\n", own[0], own[1], others[1]);
    JAGE_CHECK(!images[0].empty() && images[0] == images[1]);
    JAGE_CHECK(own[0] > 1 && others[0] == 0 && own[1] == 0 && others[1] == own[0]);
}

JAGE_TEST(shadergraphrender, a_frame_waits_for_a_shader_only_when_the_worker_begins_it_at_once) {
    namespace p = jage::platform;
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    JAGE_CHECK(h.render({}, img));
    float blue = 0.1f;
    for (const std::int64_t wait_ns : {rn::Renderer::kThreadedPipelineWaitNs, std::int64_t{0}}) {
        G g;
        const auto color = g.node("Vector3");
        g.set(color, 1, arr({0.75f}));
        g.set(color, 3, arr({blue += 0.1f}));
        g.out(color, 0);
        const auto m = h.material(g.g);
        h.renderer->set_threaded_pipelines(true, wait_ns, 100'000'000);
        int draws = 0;
        float drawn = 0;
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && drawn < 0.7f; ++draws) {
            JAGE_CHECK(h.render({{{}, m}}, img));
            drawn = Harness::at(img, 16, 16)[0];
        }
        const std::uint64_t waits = h.renderer->threaded_waits(), asked = h.renderer->threaded_jobs_asked();
        std::printf("    a wait of %lld ns: %d draws, %llu jobs asked, %llu waits\n", static_cast<long long>(wait_ns), draws, static_cast<unsigned long long>(asked), static_cast<unsigned long long>(waits));
        JAGE_CHECK(drawn > 0.7f && asked >= 2 && static_cast<std::uint64_t>(draws) > asked);
        JAGE_CHECK(wait_ns == 0 ? waits == 0 : waits >= 1 && waits <= asked);
        h.renderer->set_threaded_pipelines(false);
    }
}

JAGE_TEST(shadergraphrender, a_transparent_that_asks_writes_depth_and_hides_the_next_one_behind) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const auto glass = [&](const char* zwrite, int channel, std::uint32_t queue) {
        G g;
        std::string error;
        JAGE_CHECK(sg::set_target(g.g, "surface", json::Value("transparent"), error) && sg::set_target(g.g, "zwrite", json::Value(zwrite), error));
        const std::string c = g.node("Vector3");
        g.set(c, channel + 1, arr({1})); g.out(c, 0);
        g.set(g.block("SurfaceDescription.Alpha"), 0, arr({0.5f}));
        const std::uint32_t m = h.material(g.g);
        h.renderer->materials().set_queue(m, queue);
        return m;
    };
    const std::uint32_t blue = h.plain(0, 0, 1);
    std::vector<float> img;
    for (const char* zwrite : {"auto", "force_disabled", "force_enabled"}) {
        // the near red one draws first, the green one a metre behind it after, a blue wall behind both; the green one alone at the right
        const bool writes = std::string(zwrite) == "force_enabled";
        const std::vector<Harness::Object> objects = {{{{0, 0, -1}, 0, 12}, blue}, {{{-2, 0, 1}, 0, 4}, glass(zwrite, 0, 2999)}, {{{0, 0, 0}, 0, 8}, glass("auto", 1, 3001)}};
        const auto check = [&](const char* how) {
            const std::vector<float> want = writes ? std::vector<float>{0.5f, 0, 0.5f} : std::vector<float>{0.25f, 0.5f, 0.25f};
            const std::string what = std::string(zwrite) + ", " + how;
            JAGE_CHECK(close(Harness::at(img, 8, 16), want, 4e-3f, (what + ", behind the near one").c_str()));
            JAGE_CHECK(close(Harness::at(img, 24, 16), {0, 0.5f, 0.5f}, 4e-3f, (what + ", beside it").c_str()));
        };
        for (const std::uint32_t samples : {1u, 4u}) {
            JAGE_CHECK(h.render(objects, img, 1.25f, false, false, false, nullptr, samples));
            check(samples == 1 ? "1 sample" : "4 samples");
        }
        rn::RenderSettings temporal;
        temporal.aa_method = rn::AaMethod::Temporal;
        temporal.aa_sharpness = 0;
        h.renderer->reset_history();
        for (int i = 0; i < 4; ++i) JAGE_CHECK(h.render(objects, img, 1.25f, false, false, false, nullptr, 1, nullptr, 0.0f, &temporal));
        check("temporal");
    }
}

JAGE_TEST(shadergraphrender, ztest_clear_coat_global_properties_and_global_keywords) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    // ZTest: a red occluder over the left half in front; a green graph quad behind draws over it only with ZTest Always
    {
        const Placement left{{-2, 0, 1}, 0, 4};
        const std::uint32_t red = h.plain(1, 0, 0);
        for (const char* ztest : {"less_equal", "always"}) {
            G g;
            std::string error;
            JAGE_CHECK(sg::set_target(g.g, "ztest", json::Value(ztest), error));
            const std::string c = g.node("Vector3");
            g.set(c, 2, arr({1})); g.out(c, 0);
            JAGE_CHECK(h.render({{left, red}, {{{0, 0, 0}, 0, 8}, h.material(g.g)}}, img));
            const bool always = std::string(ztest) == "always";
            JAGE_CHECK(close(Harness::at(img, 8, 16), {always ? 0.0f : 1.0f, always ? 1.0f : 0.0f, 0}, 2e-3f, ztest));
        }
    }
    // the Lit sub-target's Clear Coat keys the coat: the same stack lights differently
    {
        std::array<float, 4> pixel[2]{};
        for (const bool coat : {false, true}) {
            sg::Graph g = sg::new_graph("coat", sg::TargetMaterial::Lit);
            std::string error, mask, smooth;
            JAGE_CHECK(sg::set_target(g, "clear_coat", json::Value(coat), error));
            JAGE_CHECK(sg::add_block(g, "SurfaceDescription.CoatMask", mask, error) && sg::add_block(g, "SurfaceDescription.CoatSmoothness", smooth, error));
            JAGE_CHECK(sg::set_input(g, mask, 0, arr({1}), error) && sg::set_input(g, smooth, 0, arr({1}), error));
            JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 4}, h.material(g)}}, img, 1.25f, false, false, true));
            pixel[coat ? 1 : 0] = Harness::at(img, 16, 16);
        }
        const float diff = std::fabs(pixel[0][0] - pixel[1][0]) + std::fabs(pixel[0][1] - pixel[1][1]) + std::fabs(pixel[0][2] - pixel[1][2]);
        if (diff < 1e-3f) std::printf("    clear coat changes nothing: (%g %g %g)\n", static_cast<double>(pixel[0][0]), static_cast<double>(pixel[0][1]), static_cast<double>(pixel[0][2]));
        JAGE_CHECK(diff > 1e-3f);
    }
    // a Global property reads Renderer::set_global_vector, not the material
    {
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "vector4", "Tint", "_SGGlobalTint", prop, error));
        JAGE_CHECK(sg::set_property(g.g, prop, "declaration", json::Value("global"), error));
        g.out(g.node("Property", setting("property", json::Value(prop))), 0);
        const std::uint32_t m = h.material(g.g);
        const float a[4] = {0.2f, 0.4f, 0.6f, 1}, b[4] = {0.9f, 0.1f, 0.3f, 1};
        h.renderer->set_global_vector("_SGGlobalTint", a);
        JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 4}, m}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.2f, 0.4f, 0.6f}, 2e-3f, "global a"));
        h.renderer->set_global_vector("_SGGlobalTint", b);
        JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 4}, m}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.9f, 0.1f, 0.3f}, 2e-3f, "global b"));
    }
    // a global keyword selects the variant every material of the graph draws with
    {
        G g;
        std::string kw, error;
        JAGE_CHECK(sg::add_keyword(g.g, "boolean", "Alert", "_SG_ALERT", kw, error));
        g.g.keywords.back().scope = sg::KeywordScope::Global;
        const std::string k = g.node("Keyword", setting("keyword", json::Value(kw))), on = g.node("Vector3"), off = g.node("Vector3");
        g.set(on, 1, arr({1})); g.set(off, 2, arr({1}));
        g.link(on, 0, k, 1); g.link(off, 0, k, 2); g.out(k, 0);
        const std::uint32_t m = h.material(g.g);
        h.renderer->set_global_keyword("_SG_ALERT", 0);
        JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 4}, m}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0, 1, 0}, 2e-3f, "global keyword off"));
        h.renderer->set_global_keyword("_SG_ALERT", 1);
        JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 4}, m}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {1, 0, 0}, 2e-3f, "global keyword on"));
    }
}

JAGE_TEST(shadergraphrender, a_named_graph_reads_its_child_off_the_frame_before_the_first_draw) {
    namespace p = jage::platform;
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "named graph first draw")) return;
    const jage::test::TempDir tmp("named-graph", false);
    const std::string root = tmp.child("source"), mounted = tmp.child("mounted");
    std::string error, prop, input, output;
    JAGE_CHECK(jage::scene::Project::create(root, "surface", error));
    sg::Graph child;
    child.name = "Channel";
    child.kind = sg::GraphKind::SubGraph;
    JAGE_CHECK(sg::add_property(child, "float", "In", "_In", prop, error));
    JAGE_CHECK(sg::add_node(child, "Property", 0, 0, setting("property", json::Value(prop)), input, error));
    const auto port = [](int id, const char* name) {
        return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(name)}, {"type", json::Value("float")}});
    };
    json::Value iface = setting("outputs", json::Value(json::Array{port(1, "Out")}));
    JAGE_CHECK(sg::add_node(child, "SubGraphOutput", 0, 0, iface, output, error));
    JAGE_CHECK(sg::connect(child, input, 0, output, 1, error));
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/channel.shadergraph.json"), child, error));
    G g;
    g.g.name = "Panel";
    g.g.path = "Surfaces";
    iface.set("inputs", json::Value(json::Array{port(0, "In")}));
    const auto pass = g.node("SubGraph", json::Value(json::Object{{"subgraph", json::Value("channel.shadergraph.json")}, {"interface", iface}, {"property_ports", setting(prop, json::Value(0))}}));
    std::string level;
    JAGE_CHECK(sg::add_property(g.g, "float", "Level", "_Level", level, error));
    g.link(g.node("Property", setting("property", json::Value(level))), 0, pass, 0);
    std::string keyword;
    JAGE_CHECK(sg::add_keyword(g.g, "boolean", "Show", "_SHOW_LEVEL", keyword, error));
    g.g.keywords.back().scope = sg::KeywordScope::Global;
    const auto select = g.node("Keyword", setting("keyword", json::Value(keyword)));
    g.link(pass, 1, select, 1);
    g.link(g.node("Vector3"), 0, select, 2);
    g.out(select, 0);
    JAGE_CHECK(sg::save_graph(p::join(root, "assets/panel.shadergraph.json"), g.g, error));
    jage::assets::Database db(root);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());

    struct Files final : p::MountedTree {
        std::string folder;
        const std::uint64_t caller = p::current_thread_id();
        mutable std::atomic<int> on_frame{0}, children{0};
        std::atomic<bool> hold{false};
        bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
            if (jage::core::on_frame_thread()) ++on_frame;
            if (relative.ends_with("channel.shadergraph.json")) {
                ++children;
                if (p::current_thread_id() != caller) while (hold.load()) p::sleep_ns(100'000);
            }
            return p::read_disk_file(p::join(folder, relative), out);
        }
        bool stat(std::string_view relative, p::FileInfo& out) const override {
            if (jage::core::on_frame_thread()) ++on_frame;
            return p::stat_beneath(p::join(folder, relative), folder, out);
        }
        bool list(std::string_view relative, std::vector<p::FileInfo>& out) const override {
            if (jage::core::on_frame_thread()) ++on_frame;
            return p::list_directory_beneath(p::join(folder, relative), folder, out);
        }
    };
    auto files = std::make_shared<Files>();
    files->folder = root;
    p::mount(mounted, files);
    const auto table = jage::build::read_project_shaders(*db.manifest_snapshot(), p::ResolvedRoot(mounted));
    const auto* entry = table->find("Surfaces/Panel");
    JAGE_CHECK(entry != nullptr);
    if (!entry) { p::unmount(mounted); return; }
    rn::RuntimeMaterial material(entry->source, sg::default_material(entry->source->graph, entry->reference, "Surfaces/Panel"));
    JAGE_CHECK(material.set_float("_Level", 0.125f));
    auto& renderer = *h.renderer;
    renderer.set_global_keyword("_SHOW_LEVEL", 1);
    const auto id = renderer.create_material("panel", material);
    files->children = 0;
    files->hold = true;
    {
        const jage::core::FrameThread frame("graph upload");
        renderer.sync_runtime_assets();
        JAGE_CHECK(renderer.bound_material(id) == 0xFFFFFFFFu);
        JAGE_CHECK(renderer.runtime_material(id)->set_float("_Level", 0.75f));
        files->hold = false;
        for (const jage::test::HangDeadline deadline(60.0); deadline.open() && renderer.bound_material(id) == 0xFFFFFFFFu;) {
            p::sleep_ns(1'000'000);
            renderer.sync_runtime_assets();
        }
    }
    const auto index = renderer.bound_material(id);
    JAGE_CHECK(index != 0xFFFFFFFFu && files->children.load() > 0 && files->on_frame.load() == 0);
    if (index != 0xFFFFFFFFu && files->on_frame.load() == 0) {
        std::vector<float> img;
        JAGE_CHECK(h.render({{{}, index}}, img));
        if (!img.empty()) JAGE_CHECK(close(Harness::at(img, 16, 16), {0.75f, 0.75f, 0.75f}, 0.01f, "late level"));
        const auto updates = renderer.runtime_material_value_updates();
        JAGE_CHECK(renderer.runtime_material(id)->set_float("_Level", 0.5f));
        renderer.sync_runtime_assets();
        JAGE_CHECK(renderer.runtime_material_value_updates() == updates + 1);
        const auto records = renderer.runtime_material_records();
        {
            const jage::core::FrameThread frame("graph variant");
            files->hold = true;
            renderer.set_global_keyword("_SHOW_LEVEL", 0);
            renderer.sync_runtime_assets();
            renderer.set_global_keyword("_SHOW_LEVEL", 1);
            files->hold = false;
            for (const jage::test::HangDeadline deadline(60.0); deadline.open() && renderer.runtime_material_records() == records;) {
                p::sleep_ns(1'000'000);
                renderer.sync_runtime_assets();
            }
        }
        JAGE_CHECK(renderer.runtime_material_records() == records + 1 && files->on_frame.load() == 0);
        JAGE_CHECK(h.render({{{}, renderer.bound_material(id)}}, img));
        if (!img.empty()) JAGE_CHECK(close(Harness::at(img, 16, 16), {0.5f, 0.5f, 0.5f}, 0.01f, "current keyword"));
    }
    JAGE_CHECK(renderer.destroy_material(id));
    p::unmount(mounted);
}

JAGE_TEST(shadergraphrender, lit_property_boxes) {
    namespace core = jage::core;
    using jage::scene::Transform;
    Harness h;
    std::string mode, prop, error;
    const bool timed = jage::platform::get_env("JAGE_GRAPH_BOX_BENCH", mode) && mode == "1";
    if (!jage::test::require_graphics_device(h.ok, "lit property boxes")) {
        JAGE_CHECK(!timed);
        return;
    }
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const auto& caps = h.dev->capabilities();
    G g;
    g.g = sg::new_graph("box", sg::TargetMaterial::Lit);
    JAGE_CHECK(sg::add_property(g.g, "color", "Tint", "_Tint", prop, error));
    g.g.properties.front().hdr = true;
    g.out(g.node("Property", setting("property", json::Value(prop))), 0);
    rn::GpuMaterial record;
    record.sampler = h.renderer->textures().sampler();
    record.smoothness = 0.5f;
    record.base_color[0] = 0.7f;
    record.base_color[1] = 0.25f;
    record.base_color[2] = 0.1f;
    h.renderer->bind_mesh(1, h.renderer->meshes().add_primitive("box", rn::make_cube(1)));
    h.renderer->bind_material(2, h.renderer->materials().add("base", record, "Lit", false, false));
    h.renderer->bind_material(3, h.material(g.g, setting("_Tint", arr({0.7f, 0.25f, 0.1f, 1}))));
    auto& w = h.world;
    const auto eye = w.create<Transform, rn::Camera>();
    w.get<Transform>(eye)->position = {0, 0, 6};
    auto* camera = w.get<rn::Camera>(eye);
    camera->clear_flags = rn::CameraClearFlags::SolidColor;
    camera->clear_color = {0, 0, 0, 1};
    camera->fov = 60;
    camera->ev100 = 15;
    const auto sun = w.create<Transform, rn::Light>();
    w.get<Transform>(sun)->rotation = rn::quat_from_euler_degrees(-25, 30, 0);
    auto* light = w.get<rn::Light>(sun);
    light->kind = rn::LightKind::Directional;
    light->shadows = false;
    rn::set_reference_intensity(*light, 1.5f);
    std::vector<jage::ecs::Entity> boxes;
    for (int y = -5; y <= 5; ++y) for (int x = -8; x <= 8; ++x) {
        const auto box = w.create<Transform, rn::MeshRenderer>();
        boxes.push_back(box);
        auto* t = w.get<Transform>(box);
        t->position = {0.62f * static_cast<float>(x), 0.60f * static_cast<float>(y), 0};
        t->scale = {0.48f, 0.54f, 0.48f};
        t->rotation = rn::quat_from_euler_degrees(0, 25, 0);
        w.get<rn::MeshRenderer>(box)->mesh.id = 1;
    }
    rn::RenderSettings settings;
    settings.width = timed ? 1280u : 160u;
    settings.height = timed ? 800u : 100u;
    settings.shadows = settings.post = false;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    for (const std::uint32_t samples : {1u, 4u}) {
        if (jage::rhi::supported_samples(caps, samples) != samples) {
            JAGE_CHECK(!timed);
            continue;
        }
        settings.msaa = samples;
        w.get<rn::Camera>(eye)->msaa = samples;
        std::vector<float> images[2];
        double cost[2]{};
        for (int graph = 0; graph < 2; ++graph) {
            w.advance_tick();
            for (const auto box : boxes) w.get<rn::MeshRenderer>(box)->material.id = graph ? 3 : 2;
            if (!h.renderer->render_to_float(w, settings, images[graph], error)) {
                std::printf("    boxes: %s\n", error.c_str());
                JAGE_CHECK(false);
                return;
            }
            if (!timed) continue;
            core::BenchSetup setup;
            setup.scene = "renderer/lit-property-boxes";
            setup.case_name = graph ? "graph" : "lit";
            setup.width = settings.width;
            setup.height = settings.height;
            setup.warmup = 60;
            setup.steps = 240;
            setup.cpu_zones = false;
            core::BenchSession session(setup);
            session.backend(jage::rhi::backend_name(caps.backend), caps.device_name, caps.timestamps, core::BenchSession::Surface::Offscreen);
            json::Value result;
            if (rn::run_bench_frames(session, *h.dev, *h.renderer, w, settings, {}, error) != core::BenchOutcome::Ran || !session.finish(result, error)) {
                std::printf("    bench: %s\n", error.c_str());
                JAGE_CHECK(false);
                return;
            }
            for (const auto& pass : result.find("metrics")->find("gpu_passes")->as_array()) {
                const auto& name = pass.find("name")->as_string();
                if (name == "forward" || name == "forward-opaque") cost[graph] += pass.find("p50_ms")->as_double();
            }
        }
        JAGE_CHECK(images[0].size() == settings.width * settings.height * 4u && images[0].size() == images[1].size());
        if (images[0].size() != images[1].size()) return;
        std::size_t lit = 0, different = 0;
        // border pixels of several samples are shaded inside the covered part, which each program rounds for itself
        const float bound = samples > 1 ? 0.005f : 0.002f;
        for (std::size_t i = 0; i < images[0].size(); ++i) {
            if (i % 4 == 0 && images[0][i] > images[0][i + 2] + 0.01f) ++lit;
            if (!(std::fabs(images[0][i] - images[1][i]) <= bound * std::max(1.0f, std::fabs(images[0][i])))) ++different;
        }
        std::printf("    MSAA %u, %zu lit pixels, %zu different channels\n", samples, lit, different);
        JAGE_CHECK(lit > images[0].size() / 16 && different == 0);
        if (timed) {
            std::printf("    MSAA %u forward median: Lit %.5f ms, graph %.5f ms\n", samples, cost[0], cost[1]);
            JAGE_CHECK(cost[0] > 0 && cost[1] > 0 && cost[1] <= 1.05 * cost[0]);
        }
    }
}

JAGE_TEST(shadergraphrender, low_lit_graph_uses_its_reduced_lighting_stage) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const std::uint32_t material = h.material(sg::new_graph("low-lit-graph", sg::TargetMaterial::Lit));
    const jage::test::TempDir log_tmp("low-graph-stage");
    const std::string log = log_tmp.child("requests.txt");
    sh::set_request_log(log);
    std::vector<float> high, low;
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 3}, material}}, high, 1.25f, false, false, true));
    h.low_forms = true;
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 3}, material}}, low, 1.25f, false, false, true));
    sh::set_request_log("");
    std::string requests;
    JAGE_CHECK(p::read_text(log, requests));
    JAGE_CHECK(requests.find("JAGE_GRAPH_REDUCED=1") != std::string::npos);
    JAGE_CHECK(high.size() == low.size() && !low.empty() && std::isfinite(low[0]));
    const auto high_center = Harness::at(high, 16, 16), low_center = Harness::at(low, 16, 16);
    JAGE_CHECK(low_center[0] + low_center[1] + low_center[2] > 0.05f);
    JAGE_CHECK(close(low_center, {high_center[0], high_center[1], high_center[2]}, 0.1f, "reduced lit graph"));
}

// The forward and depth-normals stages a frame asks for an opaque graph hold no discard on any target, an alpha clip's do (manual
// 15, "Opaque graph stages without a discard"): a discard costs Apple GPUs their hidden-surface removal.
JAGE_TEST(shadergraphrender, opaque_graph_stages_hold_no_discard_on_any_target) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    sg::Graph lg = sg::new_graph("opaque-graph", sg::TargetMaterial::Lit);
    const std::uint32_t graph_opaque = h.material(lg);
    std::string error;
    JAGE_CHECK(sg::set_target(lg, "alpha_clip", json::Value(true), error));
    const std::uint32_t graph_clip = h.material(lg);
    const sh::ProjectRootScope project(sh::cache_directory());
    const jage::test::TempDir log_tmp("opaque-stages");
    const std::string log = log_tmp.child("requests.txt");
    sh::set_request_log(log);
    std::vector<float> img;
    JAGE_CHECK(h.render({{{{-1.5f, 0, 0}, 0, 1}, graph_opaque}, {{{1.5f, 0, 0}, 0, 1}, graph_clip}}, img));
    sh::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    // the graph forward fragments the frame asked, each with its depth-normals twin: (request, holds the clips)
    std::vector<std::pair<sh::CompileRequest, bool>> stages;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t tab = line.find('\t', line.find('\t') + 1);
        sh::CompileRequest req;
        if (tab == std::string::npos || !sh::parse_request_line(std::string_view(line).substr(tab + 1), req) || req.stage != sh::Stage::Fragment) continue;
        if (req.source_path.find("/sg_") == std::string::npos || req.entry != "fsMain") continue;
        if (std::find_if(req.defines.begin(), req.defines.end(), [](const std::string& d) { return d.starts_with("JAGE_FORWARD_") || d.starts_with("JAGE_SCENE_LDR"); }) != req.defines.end()) continue;
        const bool clips = std::find(req.defines.begin(), req.defines.end(), "JAGE_GRAPH_OPAQUE=1") == req.defines.end();
        stages.emplace_back(req, clips);
        req.entry = "fsDepthNormals";
        stages.emplace_back(req, clips);
    }
    std::vector<sh::Target> targets = {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl};
#if defined(_WIN32)
    targets.push_back(sh::Target::Dxil);
#endif
    std::size_t opaque = 0, clipping = 0;
    for (auto& [req, clips] : stages) {
        (clips ? clipping : opaque) += 1;
        for (const sh::Target target : targets) {
            req.target = target;
            const sh::CompileResult r = sh::compile(req);
            if (!r.ok) std::printf("    %s %s: %s\n", std::string(sh::target_name(target)).c_str(), req.entry.c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            if (!r.ok || target == sh::Target::Dxil) continue;
            std::size_t discards = 0;
            if (target == sh::Target::Spirv) {
                // OpKill (252), OpTerminateInvocation (4416), OpDemoteToHelperInvocation (5380)
                std::vector<std::uint32_t> w(r.code.size() / 4);
                std::memcpy(w.data(), r.code.data(), w.size() * 4);
                for (std::size_t i = 5; i < w.size() && (w[i] >> 16) != 0; i += w[i] >> 16) {
                    const std::uint32_t op = w[i] & 0xFFFFu;
                    discards += op == 252 || op == 4416 || op == 5380 ? 1u : 0u;
                }
            } else {
                const std::string code(r.code.begin(), r.code.end());
                const std::string word = target == sh::Target::Metal ? "discard_fragment" : "discard";
                for (std::size_t at = code.find(word); at != std::string::npos; at = code.find(word, at + 1)) ++discards;
            }
            if ((discards == 0) == clips) std::printf("    %s %s %s: %zu discards\n", std::string(sh::target_name(target)).c_str(), req.source_path.c_str(), req.entry.c_str(), discards);
            JAGE_CHECK((discards == 0) != clips);
        }
    }
    std::printf("    %zu opaque and %zu clipping graph stages on %zu targets\n", opaque, clipping, targets.size());
    JAGE_CHECK(opaque >= 2 && clipping >= 2);
}

// An opaque cutout whose alpha crosses the clip threshold mid-frame: at MSAA 4x alpha_to_mask leaves grey pixels on the edge, without it
// none; at one sample the flag changes no bit of the frame.
JAGE_TEST(shadergraphrender, alpha_to_mask_softens_a_cutout_edge_under_msaa_4x) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const bool four = jage::rhi::supported_samples(h.dev->capabilities(), 4) == 4;
    if (!four) std::printf("    the device has no 4-sample targets: only the one-sample frames compare\n");
    std::size_t between[2] = {0, 0}, white[2] = {0, 0};
    std::vector<float> one[2];
    for (const bool mask : {false, true}) {
        G g;
        std::string error;
        JAGE_CHECK(sg::set_target(g.g, "alpha_clip", json::Value(true), error) && sg::set_target(g.g, "alpha_to_mask", json::Value(mask), error));
        const std::string c = g.node("Vector3"), uv = g.node("UV"), split = g.node("Split");
        g.set(c, 1, arr({1})); g.set(c, 2, arr({1})); g.set(c, 3, arr({1}));
        g.out(c, 0);
        g.link(uv, 0, split, 0);
        g.link(split, 1, g.block("SurfaceDescription.Alpha"), 0);
        const std::uint32_t material = h.material(g.g);
        // a quad far wider than the view: the frame holds no geometric edge, only the clip at u 0.5, a quarter pixel off a pixel border
        const float quarter_pixel = 0.25f * 2 * kCameraZ * std::tan(kPi / 6) / kSize;
        const Harness::Object quad{{{quarter_pixel, 0, 0}, 0, 100}, material};
        JAGE_CHECK(h.render({quad}, one[mask ? 1 : 0], 1.25f, false, false, false, nullptr, 1));
        if (!four) continue;
        std::vector<float> img;
        JAGE_CHECK(h.render({quad}, img, 1.25f, false, false, false, nullptr, 4));
        if (img.size() != static_cast<std::size_t>(kSize) * kSize * 4) continue;
        const float lit = Harness::at(img, kSize - 1, kSize / 2)[0];
        for (std::size_t i = 0; i < img.size(); i += 4) {
            if (img[i] > 0.02f * lit && img[i] < 0.98f * lit) ++between[mask ? 1 : 0];
            if (img[i] >= 0.98f * lit) ++white[mask ? 1 : 0];
        }
    }
    std::size_t one_differ = 0;
    for (std::size_t i = 0; i < one[0].size() && one[0].size() == one[1].size(); ++i) one_differ += std::memcmp(&one[0][i], &one[1][i], sizeof(float)) != 0 ? 1u : 0u;
    std::printf("    one sample: %zu of %zu values differ with alpha_to_mask; 4 samples: grey pixels %zu without, %zu with; lit pixels %zu and %zu\n", one_differ, one[0].size(), between[0], between[1], white[0], white[1]);
    JAGE_CHECK(!one[0].empty() && one[0].size() == one[1].size() && one_differ == 0);
    if (four) JAGE_CHECK(between[0] == 0 && between[1] >= static_cast<std::size_t>(kSize) && white[0] > 0 && white[1] > 0);
}

// The forward fragment stages of graphs that a request log holds.
std::vector<jage::shaders::CompileRequest> graph_fragments(const std::string& log, std::initializer_list<std::string_view> entries = {"fsMain"}) {
    namespace sh = jage::shaders;
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log, text));
    std::vector<sh::CompileRequest> found;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t tab = line.find('\t', line.find('\t') + 1);
        sh::CompileRequest req;
        if (tab == std::string::npos || !sh::parse_request_line(std::string_view(line).substr(tab + 1), req) || req.stage != sh::Stage::Fragment) continue;
        if (req.source_path.find("/sg_") != std::string::npos && std::find(entries.begin(), entries.end(), req.entry) != entries.end()) found.push_back(std::move(req));
    }
    return found;
}

// Bug: a cutout whose own code asks the light functions ran the sun's shadow search and the probes in its prepass, shadow and coverage stages too, which write no light.
JAGE_TEST(shadergraphrender, a_cutout_that_lights_itself_reads_no_light_where_none_is_written) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    namespace sh = jage::shaders;
    const auto port = [](std::int64_t id, const char* name, const char* type) {
        json::Object o;
        o.emplace_back("id", json::Value(id));
        o.emplace_back("name", json::Value(name));
        o.emplace_back("type", json::Value(type));
        return json::Value(std::move(o));
    };
    G g;
    std::string error;
    JAGE_CHECK(sg::set_target(g.g, "alpha_clip", json::Value(true), error));
    json::Object s;
    s.emplace_back("function", json::Value("LightsItself"));
    s.emplace_back("source_type", json::Value("string"));
    s.emplace_back("body", json::Value("float3 c, f; float s, t; float3 d = sg_main_light(PositionWS, NormalWS, c, s);\n"
                                       "for (uint i = 0u; i < sg_additional_directional_light_count(PositionWS); ++i) { (void)sg_additional_directional_light(i, PositionWS, NormalWS, s, f, t); c += f * t; }\n"
                                       "Out = c * s * saturate(dot(NormalWS, d)) + sg_baked_gi(PositionWS, NormalWS, uint2(0, 0), float2(0, 0), float2(0, 0), true) + sg_sample_sh(NormalWS)\n"
                                       "    + sg_ambient_sky() + sg_ambient_equator() + sg_ambient_ground() + sg_reflection_probe_sample(NormalWS, NormalWS, 2.0)\n"
                                       "    + sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 1.0, 1.0, 1.0);\n"
                                       "Alpha = frac(PositionWS.x);"));
    s.emplace_back("inputs", json::Value(json::Array{port(0, "PositionWS", "vector3"), port(1, "NormalWS", "vector3")}));
    s.emplace_back("outputs", json::Value(json::Array{port(2, "Out", "vector3"), port(3, "Alpha", "float")}));
    const std::string light = g.node("CustomFunction", json::Value(std::move(s)));
    g.link(g.node("Position", setting("space", json::Value("world"))), 0, light, 0);
    g.link(g.node("NormalVector", setting("space", json::Value("world"))), 0, light, 1);
    g.out(light, 2);
    g.link(light, 3, g.block("SurfaceDescription.Alpha"), 0);
    (void)h.material(g.g);
    const sh::ProjectRootScope project(sh::cache_directory());
    const jage::test::TempDir log_tmp("lightless-stages");
    const std::string log = log_tmp.child("requests.txt");
    sh::set_request_log(log);
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    settings.msaa = 4;
    JAGE_CHECK(h.renderer->census(settings, mesh_census()) > 0);
    sh::set_request_log("");
    std::size_t lit = 0, prepass = 0, casters = 0, coverage = 0;
    for (sh::CompileRequest& req : graph_fragments(log, {"fsMain", "fsDepthNormals", "fsShadow"})) {
        const bool clips_alone = std::find(req.defines.begin(), req.defines.end(), "JAGE_FORWARD_COVERAGE=1") != req.defines.end(), shades = req.entry == "fsMain" && !clips_alone;
        ++(shades ? lit : clips_alone ? coverage : req.entry == "fsShadow" ? casters : prepass);
        req.target = sh::Target::Metal;
        const sh::CompileResult r = sh::compile(req);
        if (!r.ok) std::printf("    %s: %s\n", req.entry.c_str(), r.diagnostics.c_str());
        const std::string code(r.code.begin(), r.code.end());
        std::string read;
        for (const char* name : {"gShadows", "gProbes", "gClusterLights"}) if (code.find(name) != std::string::npos) read += std::string(read.empty() ? "" : ", ") + name;
        // the ambient word comes alone, never as a member of the whole record
        const bool whole = code.find(".ambient_") != std::string::npos;
        std::printf("    %s%s: %zu bytes, reads %s%s\n", req.entry.c_str(), clips_alone ? " (coverage)" : "", code.size(), read.empty() ? "no light" : read.c_str(), whole ? ", the ambient word off the whole record" : "");
        JAGE_CHECK(r.ok && read.empty() != shades && !whole);
    }
    std::printf("    %zu lit stages, %zu of the prepass, %zu of the casters, %zu coverage stages\n", lit, prepass, casters, coverage);
    JAGE_CHECK(lit >= 1 && prepass >= 1 && casters >= 1 && (coverage >= 1 || h.dev->capabilities().backend != jage::rhi::Backend::Metal));
}

// The coverage draw runs its stage for every layer of a crown, hidden ones too: it holds no loop, whose end an alpha of the graph would set.
JAGE_TEST(shadergraphrender, a_cutouts_coverage_stage_holds_no_loop) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    if (jage::rhi::supported_samples(h.dev->capabilities(), 4) != 4) { std::printf("    the device has no 4-sample targets: no coverage draw\n"); return; }
    if (h.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) { std::printf("    the hardware spreads the samples on this backend: nothing to compile\n"); return; }
    if (!rn::prepass_depth_proven(h.dev->capabilities().backend)) { std::printf("    cutouts shade in draw order on this backend: no coverage draw\n"); return; }
    namespace sh = jage::shaders;
    sg::Graph g = sg::new_graph("cutout", sg::TargetMaterial::Lit);
    std::string error;
    JAGE_CHECK(sg::set_target(g, "alpha_clip", json::Value(true), error) && sg::set_target(g, "alpha_to_mask", json::Value(true), error));
    const std::uint32_t material = h.material(g);
    const sh::ProjectRootScope project(sh::cache_directory());
    const jage::test::TempDir log_tmp("coverage-stages");
    const std::string log = log_tmp.child("requests.txt");
    sh::set_request_log(log);
    std::vector<float> img;
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 1}, material}}, img, 1.25f, false, false, false, nullptr, 4));
    sh::set_request_log("");
    std::size_t stages = 0;
    for (sh::CompileRequest& req : graph_fragments(log)) {
        if (std::find_if(req.defines.begin(), req.defines.end(), [](const std::string& d) { return d.starts_with("JAGE_FORWARD_COVERAGE"); }) == req.defines.end()) continue;
        ++stages;
        // Metal's text carries the compiler's own helpers, one of them with a loop
        for (const sh::Target target : {sh::Target::Spirv, sh::Target::Hlsl}) {
            req.target = target;
            const sh::CompileResult r = sh::compile(req);
            if (!r.ok) std::printf("    %s: %s\n", std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            std::size_t loops = 0;
            if (target == sh::Target::Spirv) {
                std::vector<std::uint32_t> w(r.code.size() / 4);
                std::memcpy(w.data(), r.code.data(), w.size() * 4);
                for (std::size_t i = 5; i < w.size() && (w[i] >> 16) != 0; i += w[i] >> 16) loops += (w[i] & 0xFFFFu) == 246 ? 1u : 0u;  // OpLoopMerge
            } else {
                const std::string code(r.code.begin(), r.code.end());
                for (const char* word : {"for(", "for (", "while(", "while ("})
                    for (std::size_t at = code.find(word); at != std::string::npos; at = code.find(word, at + 1)) ++loops;
            }
            std::printf("    %s: %zu loops in %zu bytes\n", std::string(sh::target_name(target)).c_str(), loops, r.code.size());
            JAGE_CHECK(loops == 0);
        }
    }
    JAGE_CHECK(stages >= 1);
}

// The samples of a share: every third one from the first, for every count of 2, 4 and 8, and a share that is no number or beyond 0 to 1 stays inside the pixel.
JAGE_TEST(shadergraphrender, a_share_takes_every_third_sample_from_its_first) {
    namespace r = jage::rhi;
    namespace sh = jage::shaders;
    auto dev = jage::test::try_create_native_device("sample shares", true);
    if (!jage::test::require_graphics_device(dev != nullptr, "the samples of a share")) return;
    if (!dev->capabilities().compute) return;
    const jage::test::TempDir dir("sample-shares", false);
    JAGE_CHECK(jage::platform::create_directories(dir.path()));
    const std::string source = jage::platform::join(dir.path(), "share_check.slang"), lib = sh::engine_library_path();
    JAGE_CHECK(jage::platform::write_text(source,
        "import sample_share;\nStructuredBuffer<uint4> gAsked;\nRWStructuredBuffer<uint> gAnswers;\n"
        "[shader(\"compute\")] [numthreads(64, 1, 1)] void csMain(uint3 id : SV_DispatchThreadID) {\n    uint4 a = gAsked[id.x];\n"
        "    gAnswers[id.x] = a.w == 0u ? samples_from(a.x, a.y, a.z) : share_samples(asfloat(a.y), a.z, float3(float(a.x), 0.5 * float(a.x), 3.0));\n}\n"));
    sh::CompileRequest req;
    req.source_path = source;
    req.search_paths = {dir.path(), jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
    req.entry = "csMain";
    req.stage = sh::Stage::Compute;
    req.target = r::shader_target(*dev);
    const sh::CompileResult built = sh::compile(req);
    if (!built.ok) std::printf("    %s\n", built.diagnostics.c_str());
    JAGE_CHECK(built.ok);
    if (!built.ok) return;
    std::vector<r::ShaderBinding> bindings;
    std::uint32_t slot[2] = {};
    for (const sh::Binding& b : built.bindings) {
        bindings.push_back(r::ShaderBinding{b.name, r::BindingKind::StorageBuffer, b.set, b.slot, b.size, b.writable, b.texture});
        slot[b.name == "gAsked" ? 0 : 1] = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = built.code;
    sd.entry = sh::entry_function_name("csMain");
    sd.bindings = bindings;
    sd.threadgroup[0] = 64; sd.threadgroup[1] = sd.threadgroup[2] = 1;
    sd.code_hash = built.key;
    sd.name = "share-check";
    const std::unique_ptr<r::ShaderObject> shader = dev->create_shader(sd);
    JAGE_CHECK(shader != nullptr);
    if (!shader) return;
    r::ComputePipelineDesc cd;
    cd.compute = shader.get();
    cd.name = "share-check";
    const r::PipelineHandle pipe = dev->create_compute_pipeline(cd);
    // (first, taken, samples, 0) asks for a row, (place, the share's bits, samples, 1) for a share
    std::vector<std::array<std::uint32_t, 4>> asked;
    for (const std::uint32_t samples : {2u, 4u, 8u})
        for (std::uint32_t first = 0; first < samples; ++first)
            for (std::uint32_t taken = 0; taken <= samples; ++taken) asked.push_back({first, taken, samples, 0});
    const std::size_t rows = asked.size();
    constexpr float kOdd[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), -3.0f, 1e30f};
    for (const std::uint32_t samples : {2u, 4u, 8u})
        for (std::uint32_t place = 0; place < 40; ++place) {
            for (std::uint32_t step = 0; step <= 16; ++step) asked.push_back({place, std::bit_cast<std::uint32_t>(static_cast<float>(step) / 16.0f), samples, 1});
            for (const float share : kOdd) asked.push_back({place, std::bit_cast<std::uint32_t>(share), samples, 1});
        }
    asked.resize((asked.size() + 63) / 64 * 64, {0, 0, 2, 0});
    const auto buffer = [&](std::uint64_t size, r::MemoryKind memory, std::uint32_t usage, const void* data) {
        r::BufferDesc d;
        d.size = size; d.memory = memory; d.usage = usage; d.name = "share-check";
        const r::BufferHandle b = dev->create_buffer(d);
        JAGE_CHECK(b.valid());
        if (data != nullptr) { std::memcpy(dev->map(b), data, size); dev->unmap(b); }
        return b;
    };
    const std::uint64_t bytes = asked.size() * 4;
    const r::BufferHandle in = buffer(asked.size() * sizeof asked[0], r::MemoryKind::Upload, r::BufferUsage::Storage, asked.data());
    const r::BufferHandle out = buffer(bytes, r::MemoryKind::Device, r::BufferUsage::Storage | r::BufferUsage::CopySource, nullptr), back = buffer(bytes, r::MemoryKind::Readback, r::BufferUsage::CopyDest, nullptr);
    r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "share-check");
    cl->begin();
    const r::BufferBarrier to_write[] = {{out, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
    cl->barrier({}, to_write);
    r::ComputePassDesc pass;
    pass.name = "share-check";
    cl->begin_compute_pass(pass);
    cl->set_pipeline(pipe);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[0], in, 0);
    cl->set_parameter_buffer(r::BindingKind::StorageBuffer, slot[1], out, 0);
    cl->dispatch(static_cast<std::uint32_t>(asked.size() / 64), 1, 1);
    cl->end_compute_pass();
    const r::BufferBarrier to_back[] = {{out, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
    cl->barrier({}, to_back);
    cl->copy_buffer(out, 0, back, 0, bytes);
    cl->end();
    r::CommandList* lists[] = {cl};
    dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
    std::vector<std::uint32_t> answers(asked.size());
    std::memcpy(answers.data(), dev->map(back), bytes);
    dev->unmap(back);
    std::size_t wrong_rows = 0, wrong_shares = 0, outside = 0;
    for (std::size_t i = 0; i < asked.size(); ++i) {
        const auto [first, taken, samples, is_share] = asked[i];
        if (is_share == 0) {
            std::uint32_t want = 0;
            for (std::uint32_t k = 0; k < taken; ++k) want |= 1u << ((first + k * 3u) % samples);
            wrong_rows += answers[i] != want ? 1u : 0u;
            continue;
        }
        const float share = std::bit_cast<float>(taken);
        outside += answers[i] >> samples != 0 ? 1u : 0u;
        if (share >= 0.0f && share <= 1.0f) wrong_shares += std::popcount(answers[i]) != static_cast<int>(share * static_cast<float>(samples) + 0.5f) ? 1u : 0u;
    }
    std::printf("    %zu rows, %zu wrong; %zu shares, %zu of another count, %zu outside the pixel\n", rows, wrong_rows, asked.size() - rows, wrong_shares, outside);
    JAGE_CHECK(wrong_rows == 0 && wrong_shares == 0 && outside == 0);
    for (const r::BufferHandle b : {in, out, back}) dev->destroy(b);
    dev->destroy_command_list(cl);
    dev->destroy(pipe);
}

JAGE_TEST(shadergraphrender, lit_grating_resolves_partial_pixels_only_with_a_mask_and_several_samples) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "lit grating")) return;
    const bool four = jage::rhi::supported_samples(h.dev->capabilities(), 4) == 4;
    jage::assets::Image sheet;
    sheet.width = sheet.height = 128;
    for (int i = 0; i < 128 * 128; ++i)
        sheet.pixels.insert(sheet.pixels.end(), {255, 255, 255, static_cast<std::uint8_t>(i % 8 < 4 ? 96 : 160)});
    const rn::MaterialTextureLoader load = [&](const std::string&, jage::assets::Image& img) { img = sheet; return true; };
    std::vector<float> one, hard;
    for (const bool mask : {false, true}) {
        rn::MaterialAsset a;
        a.shader = "Lit";
        auto doc = a.to_json();
        doc.find("properties")->set("_AlphaClip", json::Value(true));
        if (mask) doc.find("properties")->set("_AlphaToMask", json::Value(true));
        std::string error;
        JAGE_CHECK(a.from_json(doc, error));
        a.textures["_BaseMap"] = "sgr/lit-grating";
        a.surface.cull = rn::RenderFace::Both;
        a.surface.emission_color = {1, 1, 1, 1};
        std::vector<std::string> issues;
        const auto id = rn::add_material_asset(h.renderer->materials(), h.renderer->textures(), mask ? "sgr/mask" : "sgr/hard", a, load, issues);
        JAGE_CHECK(issues.empty());
        const Harness::Object quad{{{0, 0, 0}, 0, 2 * kCameraZ}, id};
        std::vector<float> img;
        JAGE_CHECK(h.render({quad}, img));
        if (mask) JAGE_CHECK(!one.empty() && one == img);
        else one = img;
        if (!four) continue;
        JAGE_CHECK(h.render({quad}, img, 1.25f, false, false, false, nullptr, 4));
        if (!mask) { hard = img; continue; }
        float low = 1e6f, high = 0;
        for (std::size_t i = 0; i < hard.size(); i += 4) { low = std::min(low, hard[i]); high = std::max(high, hard[i]); }
        std::size_t partial = 0;
        for (std::size_t i = 0; i < img.size(); i += 4)
            if (img[i] > low + (high - low) * 0.2f && img[i] < high - (high - low) * 0.2f) ++partial;
        JAGE_CHECK(high > low && partial > img.size() / 16);
    }
}

// Two alpha_to_mask cutouts, one behind the other's clipped half, at MSAA 4x in each form of the forward targets: the coverage draw leaves every
// sample the depth the one draw left, so the frame is the one of draw order, the edge's grey pixels with it.
JAGE_TEST(shadergraphrender, stacked_alpha_to_mask_cutouts_shade_once_with_their_coverage) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    if (jage::rhi::supported_samples(h.dev->capabilities(), 4) != 4) { std::printf("    the device has no 4-sample targets: nothing to compare\n"); return; }
    auto cutout = [&](float red, float green) {
        G g;
        std::string error;
        JAGE_CHECK(sg::set_target(g.g, "alpha_clip", json::Value(true), error) && sg::set_target(g.g, "alpha_to_mask", json::Value(true), error));
        const std::string c = g.node("Vector3"), uv = g.node("UV"), split = g.node("Split");
        g.set(c, 1, arr({red})); g.set(c, 2, arr({green})); g.set(c, 3, arr({0}));
        g.out(c, 0);
        g.link(uv, 0, split, 0);
        g.link(split, 1, g.block("SurfaceDescription.Alpha"), 0);
        return h.material(g.g);
    };
    const float quarter_pixel = 0.25f * 2 * kCameraZ * std::tan(kPi / 6) / kSize;
    const Harness::Object back{{{-0.7f, 0, -0.5f}, 0, 100}, cutout(0, 1)}, front{{{quarter_pixel, 0, 0}, 0, 100}, cutout(1, 0)};
    const bool proven = rn::prepass_depth_proven(h.dev->capabilities().backend) && h.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    for (const rn::ForwardTargets targets : {rn::ForwardTargets::Auto, rn::ForwardTargets::Depth, rn::ForwardTargets::Motion}) {
        std::vector<float> frames[2];
        h.targets = targets;
        for (const bool equal : {false, true}) {
            rn::RenderSettings s;
            s.depth_equal = equal;
            JAGE_CHECK(h.render({back, front}, frames[equal ? 1 : 0], 1.25f, false, false, false, nullptr, 4, nullptr, 0.0f, &s));
            JAGE_CHECK(h.renderer->stats().coverage_draws == (equal && proven ? 2u : 0u) && h.renderer->stats().depth_equal_draws == h.renderer->stats().coverage_draws);
        }
        std::size_t differing = 0, grey = 0;
        for (std::size_t i = 0; i < frames[0].size() && frames[0].size() == frames[1].size(); ++i) differing += std::memcmp(&frames[0][i], &frames[1][i], sizeof(float)) != 0 ? 1u : 0u;
        const float lit = Harness::at(frames[0], kSize - 1, kSize / 2)[0];
        for (std::size_t i = 0; i < frames[1].size(); i += 4) grey += frames[1][i] > 0.02f * lit && frames[1][i] < 0.98f * lit ? 1u : 0u;
        h.targets = rn::ForwardTargets::Auto;
        std::printf("    targets %d: %zu of %zu values differ from draw order, %zu pixels of a partly covered edge\n", static_cast<int>(targets), differing, frames[0].size(), grey);
        JAGE_CHECK(!frames[0].empty() && frames[0].size() == frames[1].size() && differing == 0 && grey >= static_cast<std::size_t>(kSize));
    }
}

// Solids at MSAA 4x draw their depth first and shade against it. The frame is the one of draw order: of two surfaces at one depth the same one
// shows, a cutout lies on its wall, and a graph whose own code discards keeps its holes and shades in draw order.
JAGE_TEST(shadergraphrender, solids_shade_once_and_the_frame_is_the_one_of_draw_order) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    if (jage::rhi::supported_samples(h.dev->capabilities(), 4) != 4) { std::printf("    the device has no 4-sample targets: nothing to compare\n"); return; }
    const auto graph = [&](float red, float green, bool clip) {
        G g;
        std::string error;
        const std::string c = g.node("Vector3"), uv = g.node("UV"), split = g.node("Split");
        g.set(c, 1, arr({red})); g.set(c, 2, arr({green})); g.set(c, 3, arr({0}));
        g.out(c, 0);
        if (clip) {
            JAGE_CHECK(sg::set_target(g.g, "alpha_clip", json::Value(true), error));
            g.link(uv, 0, split, 0);
            g.link(split, 1, g.block("SurfaceDescription.Alpha"), 0);
        }
        return h.material(g.g);
    };
    G holed;
    {
        json::Value fn;
        json::ParseError why;
        JAGE_CHECK(json::parse(R"json({"function":"HalfHole","source_type":"string",
            "inputs":[{"id":0,"name":"A","type":"float"}],"outputs":[{"id":1,"name":"Out","type":"vector3"}],
            "body":"if (A < 0.5) discard; Out = float3(1.0, 0.0, 0.0);"})json", fn, why));
        const std::string uv = holed.node("UV"), split = holed.node("Split"), hole = holed.node("CustomFunction", std::move(fn));
        holed.link(uv, 0, split, 0);
        holed.link(split, 1, hole, 0);
        holed.out(hole, 1);
    }
    const Placement near_plane{{0, 0, 0}, 25, 4}, middle{{0, 0, -0.5f}, 25, 4}, far_plane{{0, 0, -1}, 25, 4};
    struct Case { const char* name; std::vector<Harness::Object> objects; std::uint32_t solids; };
    const Case cases[] = {
        {"three solids in a row", {{far_plane, h.plain(1, 0, 0)}, {middle, h.plain(0, 1, 0)}, {near_plane, graph(1, 1, false)}}, 3},
        {"two solids at one depth", {{near_plane, h.plain(1, 0, 0)}, {near_plane, h.plain(0, 1, 0)}}, 2},
        {"two graph solids at one depth", {{near_plane, graph(1, 0, false)}, {near_plane, graph(0, 1, false)}}, 2},
        {"a cutout on its wall", {{near_plane, h.plain(1, 0, 0)}, {near_plane, graph(0, 1, true)}}, 1},
        {"a graph whose own code discards", {{far_plane, h.plain(0, 1, 0)}, {near_plane, h.material(holed.g)}}, 1},
    };
    const bool proven = rn::prepass_depth_proven(h.dev->capabilities().backend) && h.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
    for (const Case& c : cases) {
        std::vector<float> frames[2];
        for (const bool equal : {false, true}) {
            rn::RenderSettings s;
            s.depth_equal = equal;
            JAGE_CHECK(h.render(c.objects, frames[equal ? 1 : 0], 1.25f, false, false, false, nullptr, 4, nullptr, 0.0f, &s));
            const std::uint32_t solids = h.renderer->stats().solid_depth_draws;
            if (equal) std::printf("    %s: %u solids shaded against their depth\n", c.name, solids);
            JAGE_CHECK(solids == (equal && proven ? c.solids : 0u));
        }
        std::size_t differing = 0, drawn = 0;
        for (std::size_t i = 0; i < frames[0].size() && frames[0].size() == frames[1].size(); ++i) {
            differing += std::memcmp(&frames[0][i], &frames[1][i], sizeof(float)) != 0 ? 1u : 0u;
            drawn += i % 4 < 2 && frames[1][i] > 0 ? 1u : 0u;
        }
        std::printf("    %s: %zu of %zu values differ from draw order\n", c.name, differing, frames[0].size());
        JAGE_CHECK(!frames[0].empty() && frames[0].size() == frames[1].size() && differing == 0 && drawn > static_cast<std::size_t>(kSize));
    }
}

// Cutouts in a row that each cover half of every pixel's samples: each place takes samples of its own, so two leave about a quarter of what lies
// behind them and four next to nothing, where one pattern for all would leave half however many there are.
JAGE_TEST(shadergraphrender, half_covered_cutouts_in_a_row_hide_what_lies_behind_them) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    if (jage::rhi::supported_samples(h.dev->capabilities(), 4) != 4) { std::printf("    the device has no 4-sample targets: nothing to compare\n"); return; }
    if (h.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) { std::printf("    the hardware spreads the samples on this backend: nothing to compare\n"); return; }
    auto cutout = [&](float alpha) {
        G g;
        std::string error;
        JAGE_CHECK(sg::set_target(g.g, "alpha_clip", json::Value(true), error) && sg::set_target(g.g, "alpha_to_mask", json::Value(true), error));
        const std::string c = g.node("Vector3"), a = g.node("Vector3"), split = g.node("Split");
        g.set(c, 1, arr({1})); g.set(c, 2, arr({1})); g.set(c, 3, arr({1})); g.set(a, 1, arr({alpha}));
        g.out(c, 0);
        g.link(a, 0, split, 0);
        g.link(split, 1, g.block("SurfaceDescription.Alpha"), 0);
        return h.material(g.g);
    };
    // an alpha on the clip threshold everywhere is a share of one half
    const std::uint32_t half = cutout(0.5f), whole = cutout(1.0f);
    auto mean = [&](std::uint32_t material, int count) {
        std::vector<Harness::Object> row;
        for (int i = 0; i < count; ++i) row.push_back({{{0, 0, -0.5f * static_cast<float>(i)}, 0, 100}, material});
        std::vector<float> img;
        JAGE_CHECK(h.render(row, img, 1.25f, false, false, false, nullptr, 4));
        double sum = 0;
        for (std::size_t i = 0; i < img.size(); i += 4) sum += static_cast<double>(img[i]);
        return sum;
    };
    const double full = mean(whole, 1), one = mean(half, 1) / full, two = mean(half, 2) / full, four = mean(half, 4) / full;
    std::printf("    of a whole surface's light one row shows %.3f, two %.3f, four %.3f\n", one, two, four);
    JAGE_CHECK(full > 0 && std::fabs(one - 0.5) < 0.03 && two > 0.68 && two < 0.85 && four > 0.85);
}

static G census_keyword_graph(std::string_view reference = "_SG_ALERT") {
    G g;
    std::string kw, error;
    JAGE_CHECK(sg::add_keyword(g.g, "boolean", "Alert", reference, kw, error));
    g.g.keywords.back().scope = sg::KeywordScope::Global;
    const std::string k = g.node("Keyword", setting("keyword", json::Value(kw))), on = g.node("Vector3"), off = g.node("Vector3");
    g.set(on, 1, arr({1})); g.set(off, 2, arr({1}));
    g.link(on, 0, k, 1); g.link(off, 0, k, 2); g.out(k, 0);
    return g;
}

// jage build's shader census (manual 28): what no frame drew is asked all the same, each material in every form it can draw in.
JAGE_TEST(shadergraphrender, the_shader_census_asks_every_form_of_every_material_without_a_frame) {
    Harness h;
    if (!h.ok) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir log_tmp_1("renderer-census");
    const std::string log = log_tmp_1.child("file.txt");
    sh::set_request_log(log);
    // an opaque Lit material, a runtime material for the keyword set, a graph whose global keyword nothing switched, decals with their layers
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    (void)rn::add_material_asset(h.renderer->materials(), h.renderer->textures(), "sgr/census-lit", lit, none, issues);
    (void)h.renderer->create_material("census-source", rn::RuntimeMaterial("Lit"));
    G g = census_keyword_graph();
    (void)h.material(g.g);
    rn::DecalSettings decals;
    decals.technique = rn::DecalSettings::Technique::DBuffer;
    decals.decal_layers = true;
    h.renderer->add_feature(std::make_unique<rn::DecalFeature>(decals));
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    rn::ShaderCensus census = mesh_census();
    census.keyword_sets = {{"_ALPHATEST_ON", "_NO_SUCH_KEYWORD"}};
    JAGE_CHECK(h.renderer->census(settings, census) > 0);
    sh::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    (void)p::remove_file(log);
    // the forward fragments of Lit the census asked, by variant
    bool fade = false, dbuffer = false, clip = false, clip_fade_dbuffer = false;
    for (std::size_t at = text.find("\tfsLit<"); at != std::string::npos; at = text.find("\tfsLit<", at + 1)) {
        const std::uint32_t v = static_cast<std::uint32_t>(std::strtoul(text.c_str() + at + 7, nullptr, 10));
        fade = fade || (v & rn::kLitLodFade) != 0;
        dbuffer = dbuffer || (v & rn::kLitDBuffer) != 0;
        clip = clip || (v & rn::kLitAlphaClip) != 0;
        clip_fade_dbuffer = clip_fade_dbuffer || ((v & rn::kLitAlphaClip) != 0 && (v & rn::kLitLodFade) != 0 && (v & rn::kLitDBuffer) != 0);
    }
    JAGE_CHECK(fade && dbuffer && clip && clip_fade_dbuffer);
    // No stylised material in this census. Emission only affects the forward fragment.
    std::set<std::uint32_t> forms;
    for (std::size_t at = text.find("\tfsLit<"); at != std::string::npos; at = text.find("\tfsLit<", at + 1)) forms.insert(static_cast<std::uint32_t>(std::strtoul(text.c_str() + at + 7, nullptr, 10)));
    bool emissive = false;
    for (const std::uint32_t v : forms) {
        emissive = emissive || (v & rn::kLitEmission) != 0;
        JAGE_CHECK(forms.contains(v ^ rn::kLitEmission));
        JAGE_CHECK((v & rn::kLitStylised) == 0);
    }
    JAGE_CHECK(emissive);
    for (const char* entry : {"\tvsLit<", "\tfsLitDepthNormals<"})
        for (std::size_t at = text.find(entry); at != std::string::npos; at = text.find(entry, at + 1)) JAGE_CHECK((std::strtoul(text.c_str() + at + std::strlen(entry), nullptr, 10) & rn::kLitEmission) == 0);
    // no vertex entry is named with the decal buffers' bit: the prepass, which draws the variant without it, takes the forward pipeline's entry
    std::size_t vertex_entries = 0;
    for (std::size_t at = text.find("\tvsLit<"); at != std::string::npos; at = text.find("\tvsLit<", at + 1), ++vertex_entries) JAGE_CHECK((std::strtoul(text.c_str() + at + 7, nullptr, 10) & rn::kLitDBuffer) == 0);
    JAGE_CHECK(vertex_entries > 0);
    // the prepass with the rendering layers target, of Lit and of the graph
    JAGE_CHECK(text.find("lit.slang\tfsLitDepthNormals<") != std::string::npos && text.find("JAGE_PREPASS_LAYERS=1") != std::string::npos);
    // both values of the graph's global keyword: two generated files, each with its five stages
    std::vector<std::string> graphs;
    for (std::size_t at = text.find("/sg_"); at != std::string::npos; at = text.find("/sg_", at + 1)) {
        const std::string file = text.substr(at + 1, text.find('\t', at) - at - 1);
        if (std::find(graphs.begin(), graphs.end(), file) == graphs.end()) graphs.push_back(file);
    }
    JAGE_CHECK(graphs.size() == 2);
    for (const std::string& file : graphs)
        for (const char* entry : {"vsMain", "fsMain", "fsDepthNormals", "vsShadow", "fsShadow"}) JAGE_CHECK(text.find(file + "\t" + entry + "\t") != std::string::npos);
    // and its prepass with the layers target, a second request of the same entry
    for (const std::string& file : graphs) JAGE_CHECK(text.find(file + "\tfsDepthNormals\t", text.find(file + "\tfsDepthNormals\t") + 1) != std::string::npos);
    // the every-path stages a variant the pack lacks draws through, and the sets built on first use
    // skinning by compute, or by vertex capture where compute writes no buffer (the GL classes)
    const jage::rhi::Capabilities& caps = h.renderer->device().capabilities();
    const char* skin = caps.compute && caps.compute_buffers ? "skinning.slang\tcsSkin\t" : "skinning.slang\tvsSkin\t";
    for (const char* entry : {"ground_splat.slang\tfsGroundSplat\t", skin, "skinned_velocity.slang\tfsVelocity\t"}) {
        const bool listed = text.find(entry) != std::string::npos;
        if (!listed) std::printf("    the census lacks %s\n", entry);
        JAGE_CHECK(listed);
    }
    // the drawn selection of the graph is as before: its keyword is still unset
    JAGE_CHECK(h.renderer->materials().global_keyword("_SG_ALERT", 7) == 7);
}

JAGE_TEST(shadergraphrender, a_blended_graph_keeps_only_its_registration_base_plain_for_each_global_selection) {
    Harness h;
    if (!h.ok) return;
    namespace sh = jage::shaders;
    G g = census_keyword_graph();
    g.g.target.surface = sg::SurfaceType::Transparent;
    (void)h.material(g.g);
    std::set<std::string> registered, drawn;
    bool extra_plain = false;
    const rn::CensusReport report{.stage = [&](const sh::CompileRequest& q, const sh::CompileResult&) {
        if (q.entry != "fsMain" || !jage::platform::file_name(q.source_path).starts_with("sg_")) return;
        const auto has = [&](const char* def) { return std::find(q.defines.begin(), q.defines.end(), def) != q.defines.end(); };
        if (has("JAGE_BLENDED=1")) {
            if (has("JAGE_GRAPH_OPAQUE=1")) drawn.insert(q.source_path);
        } else {
            registered.insert(q.source_path);
            extra_plain = extra_plain || has("JAGE_GRAPH_OPAQUE=1") || has("JAGE_FORWARD_DEPTH=1") || has("JAGE_FORWARD_MOTION=1") || has("JAGE_SCENE_LDR=1");
        }
    }, .next = [](std::size_t) { return true; }};
    rn::ShaderCensus census = mesh_census();
    census.report = &report;
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    JAGE_CHECK(h.renderer->census(settings, census) > 0);
    JAGE_CHECK(registered.size() == 2 && drawn == registered && !extra_plain);
}

JAGE_TEST(shadergraphrender, a_local_surface_override_keeps_motion_and_depth_for_both_global_selections) {
    Harness h;
    if (!h.ok) return;
    namespace sh = jage::shaders;
    const jage::test::TempDir tmp("surface-override");
    const std::string file = "switch.shadergraph.json";
    auto source = std::make_shared<rn::GraphMaterialSource>();
    source->assets_dir = tmp.path();
    source->graph = census_keyword_graph("_Surface").g;
    source->graph.target.allow_material_override = true;
    source->graph.target.alpha_clip = true;
    std::string error;
    JAGE_CHECK(sg::save_graph(tmp.child(file), source->graph, error));
    json::Value material = sg::default_material(source->graph, file, "switch");
    material.find("properties")->set("_Surface", json::Value(1));
    const auto id = h.renderer->create_material("switch", rn::RuntimeMaterial(source, material));
    std::set<std::string> plain_depth, plain_motion, blended_depth, blended_motion;
    const rn::CensusReport report{.stage = [&](const sh::CompileRequest& q, const sh::CompileResult&) {
        if (q.entry != "fsMain" || !jage::platform::file_name(q.source_path).starts_with("sg_")) return;
        const auto has = [&](const char* def) { return std::find(q.defines.begin(), q.defines.end(), def) != q.defines.end(); };
        if (has("JAGE_GRAPH_OPAQUE=1")) return;
        const bool blend = has("JAGE_BLENDED=1");
        if (has("JAGE_FORWARD_DEPTH=1")) (blend ? blended_depth : plain_depth).insert(q.source_path);
        if (has("JAGE_FORWARD_MOTION=1")) (blend ? blended_motion : plain_motion).insert(q.source_path);
    }, .next = [](std::size_t) { return true; }};
    rn::ShaderCensus census = mesh_census();
    census.report = &report;
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    settings.forward_targets = rn::ForwardTargets::Motion;
    JAGE_CHECK(h.renderer->census(settings, census) > 0);
    JAGE_CHECK(blended_motion.size() == 2 && blended_depth == blended_motion);
    JAGE_CHECK(plain_depth == blended_depth && plain_motion == blended_motion);
    auto& store = h.renderer->materials();
    JAGE_CHECK(store.transparent(h.renderer->bound_material(id)));
    JAGE_CHECK(h.renderer->runtime_material(id)->set_float("_Surface", 0));
    h.renderer->sync_runtime_assets();
    const auto handle = h.renderer->bound_material(id);
    std::set<std::string> selected;
    for (const int value : {0, 1}) {
        store.set_global_keyword("_Surface", value);
        (void)store.refresh_graph_variants();
        JAGE_CHECK(!store.transparent(handle));
        selected.emplace(store.shader_of(handle));
    }
    JAGE_CHECK(selected.size() == 2);
}

// Bug: the census asked the depth forms only while a frame had a depth reader and the velocity forms only for profiles a scene of the run
// bound; it asks the depth forms always and binds every volume profile of the project, so a later scene's motion blur has its forms.
JAGE_TEST(shadergraphrender, the_census_asks_the_depth_forms_always_and_the_velocity_forms_of_every_profile) {
    Harness h;
    if (!h.ok) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir dir_tmp_2("census-profiles", false);
    const std::string& dir = dir_tmp_2.path();
    const std::string log = p::join(dir, "requests.txt");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "CensusProfiles", error));
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    rn::VolumeProfile blur;
    blur.name = "later-scene";
    blur.settings.motion_blur.intensity = {1, true};
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/volumes")) && p::write_text(p::join(dir, "assets/volumes/later-scene.volume.json"), jage::core::json::write(blur.to_json())));
    jage::assets::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    // no reader: the depth forms, no velocity form
    sh::set_request_log(log);
    JAGE_CHECK(h.renderer->census(settings, mesh_census()) > 0);
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    JAGE_CHECK(text.find("JAGE_FORWARD_DEPTH=1") != std::string::npos && text.find("JAGE_FORWARD_MOTION=1") == std::string::npos);
    // the project's profiles bound: the velocity forms, the sky's among them
    JAGE_CHECK(rn::bind_material_assets(*h.renderer, project, error));
    sh::set_request_log(log);
    JAGE_CHECK(h.renderer->census(settings, mesh_census()) > 0);
    sh::set_request_log("");
    JAGE_CHECK(p::read_text(log, text));
    JAGE_CHECK(text.find("lit.slang\tfsLit") != std::string::npos && text.find("JAGE_FORWARD_MOTION=1") != std::string::npos && text.find("skybox.slang\tfsSky") != std::string::npos);
    JAGE_CHECK(p::remove_directory(dir));
}

// Bug: a shipping build's census bound the materials, graphs and profiles only development scenes reach, so their shaders were in the pack.
JAGE_TEST(shadergraphrender, the_census_binds_no_material_graph_or_profile_the_build_leaves_out) {
    Harness h;
    if (!h.ok) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    const jage::test::TempDir tmp("census-left-out", false);
    const std::string& dir = tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "LeftOut", error));
    rn::VolumeProfile blur;
    blur.settings.motion_blur.intensity = {1, true};
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/dev")) && p::write_text(p::join(dir, "assets/dev/blur.volume.json"), jage::core::json::write(blur.to_json())));
    JAGE_CHECK(p::write_text(p::join(dir, "assets/kept.material.json"), R"({"format": "jage-material", "shader": "Lit"})") && p::write_text(p::join(dir, "assets/dev/grey.material.json"), R"({"format": "jage-material", "shader": "Lit"})"));
    JAGE_CHECK(sg::save_graph(p::join(dir, "assets/dev/grey.shadergraph.json"), sg::new_graph("Grey", sg::TargetMaterial::Unlit), error));
    jage::assets::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    JAGE_CHECK(db.save());
    const auto id = [&](const char* path) {
        const auto rec = db.find_path(path);
        JAGE_CHECK(rec != nullptr);
        return rec != nullptr ? rec->id.str() : std::string("-");
    };
    const std::string kept = id("kept.material.json"), grey = id("dev/grey.material.json"), graph = "census-graph:" + id("dev/grey.shadergraph.json");
    const auto bound = [&](const std::string& key) { return h.renderer->materials().find(key) != 0xFFFFFFFFu; };
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    const std::string log = p::join(dir, "requests.txt");
    const auto asks_motion = [&] {
        sh::set_request_log(log);
        JAGE_CHECK(h.renderer->census(settings, mesh_census()) > 0);
        sh::set_request_log("");
        std::string text;
        JAGE_CHECK(p::read_text(log, text) && !text.empty());
        return text.find("JAGE_FORWARD_MOTION=1") != std::string::npos;
    };
    const jage::scene::LeftOutFiles left_out{{"assets/dev/blur.volume.json", "assets/dev/grey.material.json", "assets/dev/grey.shadergraph.json"}};
    JAGE_CHECK(rn::bind_material_assets(*h.renderer, project, error, {}, left_out));
    JAGE_CHECK(bound(kept) && !bound(grey) && !bound(graph) && !asks_motion());
    JAGE_CHECK(rn::bind_material_assets(*h.renderer, project, error));
    JAGE_CHECK(bound(grey) && bound(graph) && asks_motion());
}

JAGE_TEST(shadergraphrender, custom_light_helpers_skip_shadows_when_receive_shadows_is_false) {
    Harness& h = harness();
    if (!h.ok) return;
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    const std::uint32_t plane = h.renderer->meshes().add_primitive("sgr/recv-plane", rn::make_plane(1, 1));
    const std::uint32_t cube = h.renderer->meshes().add_primitive("sgr/recv-caster", rn::make_cube(1));
    rn::GpuMaterial cm;
    cm.sampler = h.renderer->textures().sampler();
    const std::uint32_t caster_mat = h.renderer->materials().add("sgr/recv-caster-mat", cm, "Lit", false, false);

    auto make_helper_graph = [&](const char* fn, const char* body) {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("world")));
        const std::string nrm = g.node("NormalVector", setting("space", json::Value("world")));
        json::Object s;
        s.emplace_back("function", json::Value(fn));
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("body", json::Value(body));
        json::Array ins;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("PositionWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{1})); o.emplace_back("name", json::Value("NormalWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        json::Array outs;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{2})); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.emplace_back(std::move(o)); }
        s.emplace_back("outputs", json::Value(std::move(outs)));
        const std::string cf = g.node("CustomFunction", json::Value(std::move(s)));
        g.link(pos, 0, cf, 0);
        g.link(nrm, 0, cf, 1);
        g.out(cf, 2);
        return h.material(g.g);
    };

    const std::uint32_t main_light_mat = make_helper_graph(
        "MainLightSample",
        "float3 col; float sh; (void)sg_main_light(PositionWS, NormalWS, col, sh); Out = col * sh;");
    const std::uint32_t translucency_mat = make_helper_graph(
        "TranslucencySample",
        "Out = sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 1.0, 0.0, 1.0);");

    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};

    auto run_graph = [&](const char* label, std::uint32_t mat_idx, std::uint64_t id_base, bool backlit) {
        jage::ecs::World w;
        std::uint64_t next_id = id_base;
        auto place = [&](std::uint32_t mesh, std::uint32_t mat, std::uint64_t mat_id, const jage::schema::Vec3& p, const jage::schema::Vec3& scale, bool recv, rn::ShadowCastingMode cast) {
            const jage::ecs::Entity e = w.create(mesh_types);
            jage::scene::Transform* t = w.get<jage::scene::Transform>(e);
            t->position = p; t->scale = scale;
            rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
            mr->mesh.id = next_id++; mr->material.id = mat_id;
            mr->receive_shadows = recv;
            mr->shadow_casting_mode = cast;
            h.renderer->bind_mesh(mr->mesh.id, mesh);
            h.renderer->bind_material(mr->material.id, mat);
        };
        place(plane, mat_idx, id_base + 50, {-2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, true, rn::ShadowCastingMode::Off);
        place(plane, mat_idx, id_base + 50, { 2.0f, 0.0f, 0.0f}, {2.5f, 1.0f, 2.5f}, false, rn::ShadowCastingMode::Off);
        place(cube, caster_mat, id_base + 51, {0.0f, 1.5f, 0.0f}, {8.0f, 0.2f, 3.0f}, true, rn::ShadowCastingMode::ShadowsOnly);
        const jage::ecs::Entity light = w.create(light_types);
        w.get<jage::scene::Transform>(light)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* dl = w.get<rn::Light>(light);
        dl->kind = rn::LightKind::Directional; rn::set_reference_intensity(*dl, 4.0f); dl->shadows = true;
        const jage::ecs::Entity camera = w.create(cam_types);
        w.get<jage::scene::Transform>(camera)->position = {0, backlit ? -10.0f : 10.0f, 0};
        w.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(backlit ? 90.0f : -90.0f, 0.0f, 0.0f);
        rn::Camera* cam = w.get<rn::Camera>(camera);
        cam->fov = 60; cam->msaa = 1; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1}; cam->ev100 = 15;
        w.advance_tick();
        rn::RenderSettings s;
        s.width = 64; s.height = 64; s.msaa = 1; s.shadows = true; s.shadow_distance = 30;
        std::vector<float> rgba;
        std::string error;
        JAGE_CHECK(h.renderer->render_to_float(w, s, rgba, error));
        auto sample = [&](int px, int py) {
            const float* q = &rgba[(static_cast<std::size_t>(py) * s.width + static_cast<std::size_t>(px)) * 4];
            return q[0] + q[1] + q[2];
        };
        const float left = sample(20, 32);
        const float right = sample(44, 32);
        std::printf("    %s: shadowed=%.4f no_recv=%.4f buckets=%u\n", label, static_cast<double>(left), static_cast<double>(right), h.renderer->stats().buckets);
        JAGE_CHECK(right > 0.1f && right > left * 2.0f);
        JAGE_CHECK(h.renderer->stats().buckets == 1u);
    };
    run_graph("sg_main_light", main_light_mat, 581000, false);
    run_graph("sg_light_translucency", translucency_mat, 582000, true);
}

// ShaderGraph loader: 16-bit colour as 8-bit twin, 16-bit normal keeps finer steps, float colour fails with one issue
JAGE_TEST(shadergraphrender, graph_material_loads_16bit_colour_as_8bit_keeps_data_precision_and_refuses_float) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    auto solid16 = [](std::uint16_t r, std::uint16_t g, std::uint16_t b, std::uint16_t a) {
        jage::assets::Image src;
        src.width = src.height = 4;
        src.format = jage::assets::PixelFormat::RGBA16;
        src.pixels.resize(4 * 4 * 8);
        const std::uint16_t px[4] = {r, g, b, a};
        for (std::size_t i = 0; i < 16; ++i) std::memcpy(src.pixels.data() + i * 8, px, 8);
        jage::assets::Image dec;
        std::string err;
        JAGE_CHECK(jage::assets::decode_image(jage::assets::encode_png(src), dec, err));
        return dec;
    };
    auto twin8 = [](const jage::assets::Image& wide) {
        jage::assets::Image eight;
        std::string err;
        JAGE_CHECK(jage::assets::decode_image_rgba8(jage::assets::encode_png(wide), eight, err));
        return eight;
    };
    const jage::assets::Image col16 = solid16(40000, 2699, 10000, 65535);
    const jage::assets::Image col8 = twin8(col16);
    const jage::assets::Image nrm16_a = solid16(32770, 32768, 65535, 65535);
    const jage::assets::Image nrm16_b = solid16(33020, 32768, 65535, 65535);
    const jage::assets::Image nrm8_a = twin8(nrm16_a);
    const jage::assets::Image nrm8_b = twin8(nrm16_b);
    jage::assets::Image hdr;
    hdr.width = hdr.height = 4; hdr.format = jage::assets::PixelFormat::RGBA32F; hdr.srgb = false;
    hdr.pixels.resize(4 * 4 * 16);
    const float hpx[4] = {0.8f, 0.3f, 0.1f, 1.0f};
    for (std::size_t i = 0; i < 16; ++i) std::memcpy(hdr.pixels.data() + i * 16, hpx, 16);
    h.images["sgr1379/col16.png"] = col16;
    h.images["sgr1379/col8.png"] = col8;
    h.images["sgr1379/nrm16a.png"] = nrm16_a;
    h.images["sgr1379/nrm16b.png"] = nrm16_b;
    h.images["sgr1379/nrm8a.png"] = nrm8_a;
    h.images["sgr1379/nrm8b.png"] = nrm8_b;
    h.images["sgr1379/hdr.exr"] = hdr;
    const Placement place{{0, 0, 0}, 0, 6};

    // 1. 16-bit colour matches its 8-bit twin
    {
        G g;
        std::string prop, err;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Base", "_BaseTex", prop, err));
        const std::string pn = g.node("Property", setting("property", json::Value(prop))), s = g.node("SampleTexture2D");
        g.link(pn, 0, s, 1); g.out(s, 0);
        std::vector<float> img16, img8;
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_BaseTex", json::Value("sgr1379/col16.png")))}}, img16));
        JAGE_CHECK(h.render({{place, h.material(g.g, json::Value(json::Object{}), setting("_BaseTex", json::Value("sgr1379/col8.png")))}}, img8));
        const jage::rhi::TextureHandle ht = h.renderer->textures().texture("sgr1379/col16.png");
        JAGE_CHECK(ht.valid() && h.dev->texture_desc(ht).format == jage::rhi::Format::RGBA8Srgb);
        const auto w8 = Harness::at(img8, 16, 16);
        JAGE_CHECK(close(Harness::at(img16, 16, 16), {w8[0], w8[1], w8[2]}, 1e-4f, "16-bit colour matches 8-bit twin"));
        // float file on the same sRGB property is refused with one issue naming property, file and format
        json::Value m = sg::default_material(g.g, "sgr1379/hdr-mat", "sgr1379/hdr-mat");
        m.set("textures", setting("_BaseTex", json::Value("sgr1379/hdr.exr")));
        const rn::MaterialTextureLoader load = [&h](const std::string& r, jage::assets::Image& img) { const auto it = h.images.find(r); if (it == h.images.end()) return false; img = it->second; return true; };
        std::vector<std::string> refused;
        (void)rn::add_graph_material(h.renderer->materials(), h.renderer->textures(), "sgr1379/hdr-mat", g.g, "sgr1379/hdr-mat", m, load, sg::GenerateOptions{}, refused);
        std::printf("    graph float colour: %s\n", refused.empty() ? "no issue" : refused[0].c_str());
        JAGE_CHECK(refused.size() == 1 && refused[0].find("_BaseTex") != std::string::npos && refused[0].find("sgr1379/hdr.exr") != std::string::npos && refused[0].find("32-bit float") != std::string::npos);
    }

    // 2. 16-bit normal map: compression: none keeps RGBA16Float precision; default rounds to 8-bit
    {
        G g;
        std::string prop, err;
        JAGE_CHECK(sg::add_property(g.g, "texture2d", "Normal", "_NormalTex", prop, err));
        const std::string pn = g.node("Property", setting("property", json::Value(prop))), s = g.node("SampleTexture2D", setting("type", json::Value("normal")));
        g.link(pn, 0, s, 1); g.out(s, 0);
        const rn::MaterialTextureLoader load = [&h](const std::string& r, jage::assets::Image& img) { const auto it = h.images.find(r); if (it == h.images.end()) return false; img = it->second; return true; };
        auto add_gmat = [&](const char* key, const char* tex, jage::assets::TextureCompression comp) {
            json::Value m = sg::default_material(g.g, key, key);
            m.set("textures", setting("_NormalTex", json::Value(tex)));
            const rn::MaterialTextureImportLoader imp = [comp](const std::string&, rn::MaterialTextureImport& out) {
                out.normal_map = true; out.role = jage::assets::TextureRole::Normal; out.compression = comp;
                return true;
            };
            std::vector<std::string> issues;
            const std::uint32_t idx = rn::add_graph_material(h.renderer->materials(), h.renderer->textures(), key, g.g, key, m, load, sg::GenerateOptions{}, issues, imp);
            JAGE_CHECK(issues.empty());
            return idx;
        };
        std::vector<float> f16a, f16b, f8a, f8b;
        JAGE_CHECK(h.render({{place, add_gmat("sgr1379/m16a", "sgr1379/nrm16a.png", jage::assets::TextureCompression::None)}}, f16a));
        JAGE_CHECK(h.render({{place, add_gmat("sgr1379/m16b", "sgr1379/nrm16b.png", jage::assets::TextureCompression::None)}}, f16b));
        JAGE_CHECK(h.render({{place, add_gmat("sgr1379/m8a", "sgr1379/nrm8a.png", jage::assets::TextureCompression::Normal)}}, f8a));
        JAGE_CHECK(h.render({{place, add_gmat("sgr1379/m8b", "sgr1379/nrm8b.png", jage::assets::TextureCompression::Normal)}}, f8b));
        const jage::rhi::TextureHandle ht = h.renderer->textures().texture("sgr1379/nrm16a.png");
        const float x16a = Harness::at(f16a, 16, 16)[0], x16b = Harness::at(f16b, 16, 16)[0];
        const float x8a = Harness::at(f8a, 16, 16)[0], x8b = Harness::at(f8b, 16, 16)[0];
        const float exp_a = 2.0f * (32770.0f / 65535.0f) - 1.0f;
        const float exp_b = 2.0f * (33020.0f / 65535.0f) - 1.0f;
        std::printf("    graph 16-bit normal: 16b=(%.6f, %.6f) exp=(%.6f, %.6f) diff=%.6f; 8b=(%.6f, %.6f) diff=%.6f; fmt=%d\n",
                    static_cast<double>(x16a), static_cast<double>(x16b), static_cast<double>(exp_a), static_cast<double>(exp_b),
                    static_cast<double>(std::fabs(x16a - x16b)),
                    static_cast<double>(x8a), static_cast<double>(x8b), static_cast<double>(std::fabs(x8a - x8b)),
                    ht.valid() ? static_cast<int>(h.dev->texture_desc(ht).format) : -1);
        JAGE_CHECK(ht.valid() && h.dev->texture_desc(ht).format == jage::rhi::Format::RGBA16Unorm);
        JAGE_CHECK(std::fabs(x16a - exp_a) <= 1e-3f && std::fabs(x16b - exp_b) <= 1e-3f);
        JAGE_CHECK(std::fabs(x8a - x8b) < 1e-6f && std::fabs(x16a - x16b) > 0.005f);
    }
}

JAGE_TEST(shadergraphrender, fog_node_and_unlit_fog_option_match_mix_fog_across_modes_1_to_3) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph fog modes 1-3")) return;
    const Placement place{{0, 0, -25.0f}, 0, 40};  // 30 m ahead of camera at z = 5
    const std::array<float, 3> base = {0.8f, 0.2f, 0.1f};
    const std::array<float, 3> fog_col = {0.1f, 0.4f, 0.9f};

    auto set_linear_base = [&](G& g) {
        const std::string c = g.node("Combine");
        g.set(c, 0, sg::float_value(base[0]));
        g.set(c, 1, sg::float_value(base[1]));
        g.set(c, 2, sg::float_value(base[2]));
        g.out(c, 5);
    };
    std::uint32_t m_unlit_off = 0, m_unlit_on = 0;
    {
        G g;
        set_linear_base(g);
        m_unlit_on = h.material(g.g);
        std::string err;
        JAGE_CHECK(sg::set_target(g.g, "fog", json::Value(false), err));
        sg::Graph saved;
        JAGE_CHECK(saved.from_json(g.g.to_json(), err));
        m_unlit_off = h.material(saved);
    }
    // Unlit with Fog node lerp(base, Fog.Color, Fog.Density)
    std::uint32_t m_unlit_node = 0;
    {
        G g;
        const std::string fog = g.node("Fog");
        const std::string lrp = g.node("Lerp");
        g.set(lrp, 0, arr({base[0], base[1], base[2], 1.0f}));
        g.link(fog, 0, lrp, 1);
        g.link(fog, 1, lrp, 2);
        g.out(lrp, 3);
        g.g.target.fog = false;
        m_unlit_node = h.material(g.g);
    }
    // Lit graph (Specular workflow, zero diffuse/specular, pure Emission = base)
    std::uint32_t m_lit_builtin = 0;
    {
        sg::Graph g = sg::new_graph("lit-fog-builtin", sg::TargetMaterial::Lit);
        std::string err;
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g, "workflow", json::Value("specular"), err));
        auto block = [&](std::string_view d) {
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b;
            std::string id;
            JAGE_CHECK(sg::add_block(g, d, id, err));
            return id;
        };
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Occlusion"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Emission"), 0, arr({base[0], base[1], base[2]}), err));
        m_lit_builtin = h.material(g);
    }
    // Lit graph reading Fog node Density into Emission (with zero diffuse/specular)
    std::uint32_t m_lit_node = 0;
    {
        sg::Graph g = sg::new_graph("lit-fog-node", sg::TargetMaterial::Lit);
        std::string err;
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g, "workflow", json::Value("specular"), err));
        auto block = [&](std::string_view d) {
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b;
            std::string id;
            JAGE_CHECK(sg::add_block(g, d, id, err));
            return id;
        };
        std::string fog;
        JAGE_CHECK(sg::add_node(g, "Fog", 0, 0, json::Value(json::Object{}), fog, err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Occlusion"), 0, arr({0}), err));
        JAGE_CHECK(sg::connect(g, fog, 1, block("SurfaceDescription.Emission"), 0, err));
        m_lit_node = h.material(g);
    }

    const rn::FogMode modes[] = {rn::FogMode::Linear, rn::FogMode::Exponential, rn::FogMode::ExponentialSquared};
    for (const rn::FogMode mode : modes) {
        rn::Environment env;
        env.ambient_mode = rn::AmbientMode::Flat;
        env.ambient_intensity = 0.0f;
        env.fog = true;
        env.fog_mode = mode;
        env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
        env.fog_start = 10.0f;
        env.fog_end = 50.0f;
        env.fog_density = 0.03f;

        std::vector<float> img_off, img_on, img_node, img_lit, img_lit_node;
        JAGE_CHECK(h.render({{place, m_unlit_off}}, img_off, 1.25f, false, false, false, &env));
        JAGE_CHECK(h.render({{place, m_unlit_on}}, img_on, 1.25f, false, false, false, &env));
        JAGE_CHECK(h.render({{place, m_unlit_node}}, img_node, 1.25f, false, false, false, &env));
        JAGE_CHECK(h.render({{place, m_lit_builtin}}, img_lit, 1.25f, false, false, false, &env));
        JAGE_CHECK(h.render({{place, m_lit_node}}, img_lit_node, 1.25f, false, false, false, &env));
        const auto p_off = Harness::at(img_off, 16, 16);
        const auto p_on = Harness::at(img_on, 16, 16);
        const auto p_node = Harness::at(img_node, 16, 16);
        const auto p_lit = Harness::at(img_lit, 16, 16);
        const auto p_lit_node = Harness::at(img_lit_node, 16, 16);

        // Compute closed-form expected visibility at view_depth = 30.0, near = 0.1
        const float z = 30.0f - 0.1f;
        const float depth = env.fog_density * z;
        float visible = 1.0f;
        if (mode == rn::FogMode::Linear) visible = std::clamp((env.fog_end - z) / (env.fog_end - env.fog_start), 0.0f, 1.0f);
        else if (mode == rn::FogMode::Exponential) visible = std::exp(-depth);
        else if (mode == rn::FogMode::ExponentialSquared) visible = std::exp(-depth * depth);
        const float density = 1.0f - visible;
        const std::vector<float> want_fogged = {
            fog_col[0] + (base[0] - fog_col[0]) * visible,
            fog_col[1] + (base[1] - fog_col[1]) * visible,
            fog_col[2] + (base[2] - fog_col[2]) * visible,
        };
        const std::vector<float> want_lit_node = {
            fog_col[0] + (density - fog_col[0]) * visible,
            fog_col[1] + (density - fog_col[1]) * visible,
            fog_col[2] + (density - fog_col[2]) * visible,
        };
        JAGE_CHECK(close(p_off, {base[0], base[1], base[2]}, 1e-2f, "unlit fog=false stays unfogged"));
        JAGE_CHECK(close(p_on, want_fogged, 1e-2f, "unlit fog=true matches mix_fog"));
        JAGE_CHECK(close(p_node, want_fogged, 1e-2f, "unlit Fog node lerp matches mix_fog"));
        JAGE_CHECK(close(p_lit, want_fogged, 1e-2f, "lit built-in fog matches mix_fog"));
        JAGE_CHECK(close(p_lit_node, want_lit_node, 1e-2f, "lit Fog node density matches mode"));
    }
}

namespace {
float display_encode(float v) { v = std::max(v, 0.0f); return v > 0.0031308f ? 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f : 12.92f * v; }
float display_decode(float v) { v = std::max(v, 0.0f); return v > 0.04045f ? std::pow((v + 0.055f) / 1.055f, 2.4f) : v / 12.92f; }
// the largest channel distance of two linear colours in 8-bit display levels
float display_levels(const std::array<float, 4>& got, const std::vector<float>& want) {
    float worst = 0;
    for (std::size_t i = 0; i < want.size(); ++i) worst = std::max(worst, 255.0f * std::fabs(display_encode(got[i]) - display_encode(want[i])));
    return worst;
}
bool same_bytes(const std::vector<float>& a, const std::vector<float>& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0; }
}  // namespace

// Environment.fog_display_mix: at half linear fog a 0.5 grey surface reads decode(0.5 encode(c) + 0.5 encode(F)) within one level on
// built-in Lit, a Lit graph, an Unlit graph and the sg_fog_* helpers; modes 2, 3 and 4 and the option off stay byte for byte
JAGE_TEST(shadergraphrender, display_encoded_linear_fog_mixes_in_srgb_and_leaves_other_modes_byte_equal) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "display-encoded linear fog")) return;
    rn::link_renderer_components();
    const auto* env_type = jage::schema::find_type("Environment");
    bool has_field = false;
    if (env_type != nullptr) for (const auto& f : env_type->fields) has_field = has_field || f.name == "fog_display_mix";
    JAGE_CHECK(has_field);

    const Placement place{{0, 0, -25.0f}, 0, 40};  // view depth 30, 29.9 past the near plane
    const float grey = 0.5f;
    const std::array<float, 3> fog_col = {0.1f, 0.4f, 0.9f};
    std::uint32_t m_lit = 0;
    {
        rn::MaterialAsset a;
        a.shader = "Lit";
        a.surface.base_color = {0, 0, 0, 1};
        a.surface.emission_color = {grey, grey, grey, 1};
        a.surface.specular_highlights = false;
        a.surface.environment_reflections = false;
        a.surface.cull = rn::RenderFace::Both;
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        m_lit = rn::add_material_asset(h.renderer->materials(), h.renderer->textures(), "sgr/lit-display-fog", a, none, issues);
        JAGE_CHECK(m_lit != 0);
    }
    std::uint32_t m_lit_graph = 0;
    {
        sg::Graph g = sg::new_graph("lit-display-fog", sg::TargetMaterial::Lit);
        std::string err;
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g, "workflow", json::Value("specular"), err));
        auto block = [&](std::string_view d) {
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b;
            std::string id;
            JAGE_CHECK(sg::add_block(g, d, id, err));
            return id;
        };
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Occlusion"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Emission"), 0, arr({grey, grey, grey}), err));
        m_lit_graph = h.material(g);
    }
    std::uint32_t m_unlit_graph = 0;
    {
        G g;
        std::string err;
        JAGE_CHECK(sg::set_target(g.g, "fog", json::Value(true), err));
        const std::string c = g.node("Combine");
        for (int i = 0; i < 3; ++i) g.set(c, i, sg::float_value(grey));
        g.out(c, 5);
        m_unlit_graph = h.material(g.g);
    }
    // an Unlit graph without built-in fog mixing through sg_fog_mix(colour, sg_fog_color_at, sg_fog_amount)
    std::uint32_t m_helpers = 0;
    {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("world")));
        json::Object s;
        s.emplace_back("function", json::Value("DisplayFogHelpers"));
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("body", json::Value("Out = sg_fog_mix(float3(0.5, 0.5, 0.5), sg_fog_color_at(PositionWS), sg_fog_amount(PositionWS));"));
        json::Array ins;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("PositionWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        json::Array outs;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{1})); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.emplace_back(std::move(o)); }
        s.emplace_back("outputs", json::Value(std::move(outs)));
        const std::string cf = g.node("CustomFunction", json::Value(std::move(s)));
        g.link(pos, 0, cf, 0);
        g.out(cf, 1);
        g.g.target.fog = false;
        m_helpers = h.material(g.g);
    }
    std::uint32_t m_additive = 0;
    {
        rn::MaterialAsset a;
        a.shader = "ParticlesUnlit";
        a.particle.surface = rn::SurfaceType::Transparent;
        a.particle.blend = rn::BlendMode::Additive;
        a.particle.cull = rn::RenderFace::Both;
        a.particle.base_color = {grey, grey, grey, 1.0f};
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        m_additive = rn::add_material_asset(h.renderer->materials(), h.renderer->textures(), "sgr/particle-add-display-fog", a, none, issues);
        JAGE_CHECK(m_additive != 0);
    }

    rn::Environment env;
    env.ambient_mode = rn::AmbientMode::Flat;
    env.ambient_sky_color = {0, 0, 0, 1};
    env.ambient_intensity = 0.0f;
    env.fog_mode = rn::FogMode::Linear;
    env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
    env.fog_start = 9.9f;
    env.fog_end = 49.9f;
    env.fog_density = 0.03f;
    const float visible = (env.fog_end - 29.9f) / (env.fog_end - env.fog_start);
    const std::uint32_t mats[] = {m_lit, m_lit_graph, m_unlit_graph, m_helpers, m_additive};
    const char* names[] = {"built-in Lit", "Lit graph", "Unlit graph fog=true", "sg_fog_mix helpers", "additive particle"};
    for (std::size_t k = 0; k < std::size(mats); ++k) {
        rn::Environment clear = env, off = env, on = env;
        on.fog = off.fog = true;
        on.fog_display_mix = true;
        std::vector<float> img_clear, img_off, img_on;
        JAGE_CHECK(h.render({{place, mats[k]}}, img_clear, 1.25f, false, false, false, &clear));
        JAGE_CHECK(h.render({{place, mats[k]}}, img_off, 1.25f, false, false, false, &off));
        JAGE_CHECK(h.render({{place, mats[k]}}, img_on, 1.25f, false, false, false, &on));
        const auto c = Harness::at(img_clear, 16, 16), b = Harness::at(img_off, 16, 16), d = Harness::at(img_on, 16, 16);
        JAGE_CHECK(close(c, {grey, grey, grey}, 1e-2f, names[k]));
        const bool additive = mats[k] == m_additive;
        std::vector<float> want_off(3), want_on(3);
        for (std::size_t i = 0; i < 3; ++i) {
            const float f = additive ? 0.0f : fog_col[i];
            want_off[i] = f + (c[i] - f) * visible;
            want_on[i] = display_decode(display_encode(f) + (display_encode(c[i]) - display_encode(f)) * visible);
        }
        const float levels_on = display_levels(d, want_on), levels_off = display_levels(b, want_off);
        std::printf("    %s: off (%g %g %g) on (%g %g %g), want on (%g %g %g), %g / %g levels off\n", names[k], static_cast<double>(b[0]), static_cast<double>(b[1]), static_cast<double>(b[2]),
                    static_cast<double>(d[0]), static_cast<double>(d[1]), static_cast<double>(d[2]), static_cast<double>(want_on[0]), static_cast<double>(want_on[1]), static_cast<double>(want_on[2]),
                    static_cast<double>(levels_on), static_cast<double>(levels_off));
        JAGE_CHECK(levels_on <= 1.0f && levels_off <= 1.0f);
        JAGE_CHECK(display_levels(d, std::vector<float>(b.begin(), b.begin() + 3)) > 4.0f);

        for (const rn::FogMode mode : {rn::FogMode::Exponential, rn::FogMode::ExponentialSquared}) {
            off.fog_mode = on.fog_mode = mode;
            std::vector<float> m_off, m_on;
            JAGE_CHECK(h.render({{place, mats[k]}}, m_off, 1.25f, false, false, false, &off));
            JAGE_CHECK(h.render({{place, mats[k]}}, m_on, 1.25f, false, false, false, &on));
            JAGE_CHECK(same_bytes(m_off, m_on));
        }
        off.fog_mode = on.fog_mode = rn::FogMode::Linear;
        rn::FrameOverride ov;
        ov.active = true;
        ov.fog = true;
        ov.fog_medium = true;
        ov.fog_color[0] = 0.10f; ov.fog_color[1] = 0.14f; ov.fog_color[2] = 0.20f;
        ov.fog_air[0] = 0.004f; ov.fog_air[1] = 0.005f; ov.fog_air[2] = 0.007f; ov.fog_air[3] = 0.025f;
        h.renderer->set_frame_override(ov);
        std::vector<float> w_off, w_on;
        JAGE_CHECK(h.render({{place, mats[k]}}, w_off, 1.25f, false, false, false, &off));
        JAGE_CHECK(h.render({{place, mats[k]}}, w_on, 1.25f, false, false, false, &on));
        h.renderer->set_frame_override({});
        JAGE_CHECK(same_bytes(w_off, w_on));
        const float medium_levels = display_levels(Harness::at(w_off, 16, 16), {c[0], c[1], c[2]});
        JAGE_CHECK(mats[k] == m_helpers ? medium_levels <= 1.0f : medium_levels > 4.0f);  // the helpers carry no mode 4 code
    }
}

JAGE_TEST(shadergraphrender, linear_fog_height_factor_sun_inscatter_and_additive_particles) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "linear fog height and sun in-scatter")) return;

    // Schema exposes the three new Environment fields (with fog_sun_anisotropy clamped to [0, 0.95])
    rn::link_renderer_components();
    const auto* env_type = jage::schema::find_type("Environment");
    auto find_field = [&](std::string_view name) -> const jage::schema::Field* {
        if (env_type == nullptr) return nullptr;
        for (const auto& f : env_type->fields) if (f.name == name) return &f;
        return nullptr;
    };
    const auto* f_aniso = find_field("fog_sun_anisotropy");
    JAGE_CHECK(find_field("fog_height_scale") != nullptr && find_field("fog_sun_inscatter") != nullptr && f_aniso != nullptr && f_aniso->has_min && f_aniso->min == 0.0 && f_aniso->has_max && f_aniso->max == 0.95);

    const std::array<float, 3> base = {0.8f, 0.2f, 0.1f};
    const std::array<float, 3> fog_col = {0.2f, 0.3f, 0.4f};
    const std::uint32_t m_unlit_builtin = h.plain(base[0], base[1], base[2]);

    // Unlit shader graph using Fog node lerp(base, Fog.Color, Fog.Density)
    std::uint32_t m_fog_node = 0;
    {
        G g;
        const std::string fog = g.node("Fog");
        const std::string lrp = g.node("Lerp");
        g.set(lrp, 0, arr({base[0], base[1], base[2], 1.0f}));
        g.link(fog, 0, lrp, 1);
        g.link(fog, 1, lrp, 2);
        g.out(lrp, 3);
        g.g.target.fog = false;
        m_fog_node = h.material(g.g);
    }
    // Unlit shader graph with target.fog = true
    std::uint32_t m_unlit_fog = 0;
    {
        G g;
        std::string err;
        JAGE_CHECK(sg::set_target(g.g, "fog", json::Value(true), err));
        const std::string c = g.node("Combine");
        g.set(c, 0, sg::float_value(base[0]));
        g.set(c, 1, sg::float_value(base[1]));
        g.set(c, 2, sg::float_value(base[2]));
        g.out(c, 5);
        m_unlit_fog = h.material(g.g);
    }
    // The earlier linear fog CustomFunction baselines (apply_fog = false) evaluating the verbatim earlier formula
    std::uint32_t m_pre2012_node = 0;
    {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("object")));
        json::Object s;
        s.emplace_back("function", json::Value("Pre2012LinearFogNode"));
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("body", json::Value(
            "float view_depth = -sg_transform_world_to_view(sg_transform_object_to_world(PositionOS)).z;\n"
            "float z = max(view_depth - sg_projection_params.y, 0.0);\n"
            "float visible = saturate(z * gCamera.fog_params.z + gCamera.fog_params.w);\n"
            "Color = sg_fog_color;\n"
            "Density = 1.0 - visible;"));
        json::Array ins;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("PositionOS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        json::Array outs;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{1})); o.emplace_back("name", json::Value("Color")); o.emplace_back("type", json::Value("vector4")); outs.emplace_back(std::move(o)); }
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{2})); o.emplace_back("name", json::Value("Density")); o.emplace_back("type", json::Value("float")); outs.emplace_back(std::move(o)); }
        s.emplace_back("outputs", json::Value(std::move(outs)));
        const std::string cf = g.node("CustomFunction", json::Value(std::move(s)));
        g.link(pos, 0, cf, 0);
        const std::string lrp = g.node("Lerp");
        g.set(lrp, 0, arr({base[0], base[1], base[2], 1.0f}));
        g.link(cf, 1, lrp, 1);
        g.link(cf, 2, lrp, 2);
        g.out(lrp, 3);
        g.g.target.fog = false;
        m_pre2012_node = h.material(g.g);
    }
    std::uint32_t m_pre2012_unlit_fog = 0;
    {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("world")));
        json::Object s;
        s.emplace_back("function", json::Value("Pre2012LinearFogUnlit"));
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("body", json::Value(
            "float z = max(-sg_transform_world_to_view(PositionWS).z - sg_projection_params.y, 0.0);\n"
            "float visible = saturate(z * gCamera.fog_params.z + gCamera.fog_params.w);\n"
            "Out = lerp(gCamera.fog_color.rgb, float3(0.8, 0.2, 0.1), visible);"));
        json::Array ins;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("PositionWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        json::Array outs;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{1})); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.emplace_back(std::move(o)); }
        s.emplace_back("outputs", json::Value(std::move(outs)));
        const std::string cf = g.node("CustomFunction", json::Value(std::move(s)));
        g.link(pos, 0, cf, 0);
        g.out(cf, 1);
        g.g.target.fog = false;
        m_pre2012_unlit_fog = h.material(g.g);
    }
    // Additive ParticlesUnlit and additive Unlit ShaderGraph (must fade toward black, never toward fog colour)
    const std::array<float, 3> add_base = {0.9f, 0.7f, 0.5f};
    std::uint32_t m_particle_add = 0;
    {
        rn::MaterialAsset a;
        a.shader = "ParticlesUnlit";
        a.particle.surface = rn::SurfaceType::Transparent;
        a.particle.blend = rn::BlendMode::Additive;
        a.particle.cull = rn::RenderFace::Both;
        a.particle.base_color = {add_base[0], add_base[1], add_base[2], 1.0f};
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        m_particle_add = rn::add_material_asset(h.renderer->materials(), h.renderer->textures(), "sgr/particle-add-fog", a, none, issues);
        JAGE_CHECK(issues.empty() && m_particle_add != 0);
    }
    std::uint32_t m_graph_add = 0;
    {
        G g;
        std::string err;
        JAGE_CHECK(sg::set_target(g.g, "surface", json::Value("transparent"), err));
        JAGE_CHECK(sg::set_target(g.g, "alpha_mode", json::Value("additive"), err));
        JAGE_CHECK(sg::set_target(g.g, "fog", json::Value(true), err));
        const std::string c = g.node("Combine");
        g.set(c, 0, sg::float_value(add_base[0]));
        g.set(c, 1, sg::float_value(add_base[1]));
        g.set(c, 2, sg::float_value(add_base[2]));
        g.out(c, 5);
        m_graph_add = h.material(g.g);
    }

    const Placement plate_mid{{0, 0, -55.0f}, 0, 120};  // 60 m ahead of camera at z = 5
    const Harness::SunLight warm_toward{0.0f, 180.0f, {1.0f, 0.8f, 0.4f, 1.0f}};
    const Harness::SunLight warm_away{0.0f, 0.0f, {1.0f, 0.8f, 0.4f, 1.0f}};

    // 1. Default bit-exactness against verbatim earlier linear fog baselines at H = 0 and H = +inf with k = 0
    {
        rn::Environment env0;
        env0.ambient_mode = rn::AmbientMode::Flat;
        env0.ambient_intensity = 0.0f;
        env0.fog = true;
        env0.fog_mode = rn::FogMode::Linear;
        env0.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
        env0.fog_start = 10.0f;
        env0.fog_end = 110.0f;
        rn::Environment env_inf = env0;
        env_inf.fog_height_scale = std::numeric_limits<float>::infinity();
        env_inf.fog_sun_inscatter = 0.0f;
        env_inf.fog_sun_anisotropy = 0.6f;

        std::vector<float> img0, img_inf, img_node0, img_node_inf, img_unlit0, img_unlit_inf, img_pre_node, img_pre_unlit;
        JAGE_CHECK(h.render({{plate_mid, m_unlit_builtin}}, img0, 1.25f, false, false, false, &env0, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_unlit_builtin}}, img_inf, 1.25f, false, false, false, &env_inf, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_fog_node}}, img_node0, 1.25f, false, false, false, &env0, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_fog_node}}, img_node_inf, 1.25f, false, false, false, &env_inf, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_unlit_fog}}, img_unlit0, 1.25f, false, false, false, &env0, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_unlit_fog}}, img_unlit_inf, 1.25f, false, false, false, &env_inf, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_pre2012_node}}, img_pre_node, 1.25f, false, false, false, &env0, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_mid, m_pre2012_unlit_fog}}, img_pre_unlit, 1.25f, false, false, false, &env0, 1, &warm_toward));
        JAGE_CHECK(img0.size() == img_inf.size() && std::memcmp(img0.data(), img_inf.data(), img0.size() * sizeof(float)) == 0);
        JAGE_CHECK(img_node0.size() == img_pre_node.size() && std::memcmp(img_node0.data(), img_pre_node.data(), img_node0.size() * sizeof(float)) == 0);
        JAGE_CHECK(img_node_inf.size() == img_pre_node.size() && std::memcmp(img_node_inf.data(), img_pre_node.data(), img_node_inf.size() * sizeof(float)) == 0);
        JAGE_CHECK(img_unlit0.size() == img_pre_unlit.size() && std::memcmp(img_unlit0.data(), img_pre_unlit.data(), img_unlit0.size() * sizeof(float)) == 0);
        JAGE_CHECK(img_unlit_inf.size() == img_pre_unlit.size() && std::memcmp(img_unlit_inf.data(), img_pre_unlit.data(), img_unlit_inf.size() * sizeof(float)) == 0);
    }

    // 2. Height factor: H = 120 m, k = 0; fog thins above eye (clamped at 0.5) and thickens below eye (clamped at 1.5)
    {
        rn::Environment env;
        env.ambient_mode = rn::AmbientMode::Flat;
        env.ambient_intensity = 0.0f;
        env.fog = true;
        env.fog_mode = rn::FogMode::Linear;
        env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
        env.fog_start = 10.0f;
        env.fog_end = 110.0f;
        env.fog_height_scale = 120.0f;
        env.fog_sun_inscatter = 0.0f;

        // Place huge horizontal-distance quads at exact world heights and pitch camera so center pixel (16, 16) hits exact height y at view depth ~60 m
        auto sample_at_dy = [&](float dy, std::uint32_t mat, std::array<float, 4>& out_px, float& out_view_depth) {
            const float dist = 60.0f;
            const float horiz = std::sqrt(std::max(dist * dist - dy * dy, 1.0f));
            const float pitch = std::atan2(dy, horiz) * 180.0f / kPi;
            // Quad facing camera at (0, dy, kCameraZ - horiz)
            const Placement pl{{0.0f, dy, kCameraZ - horiz}, 0.0f, 300.0f};
            std::vector<float> img;
            JAGE_CHECK(h.render({{pl, mat}}, img, 1.25f, false, false, false, &env, 1, nullptr, pitch));
            out_px = Harness::at(img, 16, 16);
            out_view_depth = dist;
        };

        // Test y_diff = 0 (hf=1.0), +30 (hf=exp(-0.25)=0.7788), -40 (hf=exp(1/3)=1.3956)
        // Also test clamp at 0.5 and 1.5 with smaller H = 30 m at dy = +45 (exp(-1.5)=0.223 -> 0.5) and dy = -45 (exp(+1.5)=4.48 -> 1.5)
        struct HCase { float H; float dy; float want_hf; const char* label; };
        const HCase cases[] = {
            {120.0f, 0.0f, 1.0f, "eye-level"},
            {120.0f, 30.0f, std::exp(-30.0f / 120.0f), "above-eye"},
            {120.0f, -40.0f, std::exp(40.0f / 120.0f), "below-eye"},
            {30.0f, 45.0f, 0.5f, "clamp-low"},
            {30.0f, -45.0f, 1.5f, "clamp-high"},
        };
        float r_eye = 0.0f, r_above = 0.0f, r_below = 0.0f;
        for (const HCase& hc : cases) {
            env.fog_height_scale = hc.H;
            std::array<float, 4> px_builtin{}, px_node{};
            float vd = 0.0f;
            sample_at_dy(hc.dy, m_unlit_builtin, px_builtin, vd);
            sample_at_dy(hc.dy, m_fog_node, px_node, vd);
            const float z = vd - 0.1f;
            const float c_base = 1.0f - std::clamp((env.fog_end - z) / (env.fog_end - env.fog_start), 0.0f, 1.0f);
            const float c_mod = std::clamp(c_base * hc.want_hf, 0.0f, 1.0f);
            const float vis = 1.0f - c_mod;
            const std::vector<float> want = {
                fog_col[0] + (base[0] - fog_col[0]) * vis,
                fog_col[1] + (base[1] - fog_col[1]) * vis,
                fog_col[2] + (base[2] - fog_col[2]) * vis,
            };
            JAGE_CHECK(close(px_builtin, want, 2e-2f, hc.label));
            JAGE_CHECK(close(px_node, want, 2e-2f, hc.label));
            if (hc.dy == 0.0f) r_eye = px_builtin[0];
            if (hc.dy == 30.0f) r_above = px_builtin[0];
            if (hc.dy == -40.0f) r_below = px_builtin[0];
        }
        // Higher red means closer to base (0.8) than fog_col (0.2), so less fog above eye and more fog below eye
        JAGE_CHECK(r_above > r_eye + 0.04f && r_below < r_eye - 0.05f);
    }

    // 3. Sun in-scatter: toward sun reaches (1 + k) * fog_color * sun_tint, away from sun stays near fog_color (modes 1, 2, 3)
    {
        const float k = 0.3f, g = 0.6f;
        const float sr = warm_toward.color.r, sg_c = warm_toward.color.g, sb = warm_toward.color.b;
        const float luma = 0.2126f * sr + 0.7152f * sg_c + 0.0722f * sb;
        const std::vector<float> want_toward = {
            (1.0f + k) * fog_col[0] * (sr / luma),
            (1.0f + k) * fog_col[1] * (sg_c / luma),
            (1.0f + k) * fog_col[2] * (sb / luma),
        };
        const float phase_away = std::pow(((1.0f - g) * (1.0f - g)) / (1.0f + g * g + 2.0f * g), 1.5f);
        const std::vector<float> want_away = {
            fog_col[0] + (want_toward[0] - fog_col[0]) * phase_away,
            fog_col[1] + (want_toward[1] - fog_col[1]) * phase_away,
            fog_col[2] + (want_toward[2] - fog_col[2]) * phase_away,
        };
        const Placement plate_full_fog{{0, 0, -55.0f}, 0, 120};  // 60 m -> full fog (c = 1.0)
        for (const rn::FogMode mode : {rn::FogMode::Linear, rn::FogMode::Exponential, rn::FogMode::ExponentialSquared}) {
            rn::Environment env;
            env.ambient_mode = rn::AmbientMode::Flat;
            env.ambient_intensity = 0.0f;
            env.fog = true;
            env.fog_mode = mode;
            env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
            env.fog_start = 0.0f;
            env.fog_end = 10.0f;
            env.fog_density = 0.5f;  // exp(-0.5 * 60) ~ 0 -> 100% fog colour in modes 2 & 3 too
            env.fog_sun_inscatter = k;
            env.fog_sun_anisotropy = g;

            std::vector<float> img_t_b, img_a_b, img_t_n, img_a_n, img_t_u;
            JAGE_CHECK(h.render({{plate_full_fog, m_unlit_builtin}}, img_t_b, 1.25f, false, false, false, &env, 1, &warm_toward));
            JAGE_CHECK(h.render({{plate_full_fog, m_unlit_builtin}}, img_a_b, 1.25f, false, false, false, &env, 1, &warm_away));
            JAGE_CHECK(h.render({{plate_full_fog, m_fog_node}}, img_t_n, 1.25f, false, false, false, &env, 1, &warm_toward));
            JAGE_CHECK(h.render({{plate_full_fog, m_fog_node}}, img_a_n, 1.25f, false, false, false, &env, 1, &warm_away));
            JAGE_CHECK(h.render({{plate_full_fog, m_unlit_fog}}, img_t_u, 1.25f, false, false, false, &env, 1, &warm_toward));

            JAGE_CHECK(close(Harness::at(img_t_b, 16, 16), want_toward, 1e-2f, "mix_fog toward sun"));
            JAGE_CHECK(close(Harness::at(img_a_b, 16, 16), want_away, 1e-2f, "mix_fog away from sun"));
            JAGE_CHECK(close(Harness::at(img_t_n, 16, 16), want_toward, 1e-2f, "Fog node toward sun"));
            JAGE_CHECK(close(Harness::at(img_a_n, 16, 16), want_away, 1e-2f, "Fog node away from sun"));
            JAGE_CHECK(close(Harness::at(img_t_u, 16, 16), want_toward, 1e-2f, "Unlit target.fog toward sun"));
        }

        // 4. Additive particle and additive shader graph fade toward black in full and partial linear fog (never add fog_color or sun in-scatter)
        rn::Environment env_add;
        env_add.ambient_mode = rn::AmbientMode::Flat;
        env_add.ambient_intensity = 0.0f;
        env_add.fog = true;
        env_add.fog_mode = rn::FogMode::Linear;
        env_add.fog_color = {0.8f, 0.6f, 0.4f, 1.0f};
        env_add.fog_start = 0.0f;
        env_add.fog_end = 10.0f;
        env_add.fog_sun_inscatter = k;
        env_add.fog_sun_anisotropy = g;
        std::vector<float> img_p_full, img_g_full;
        JAGE_CHECK(h.render({{plate_full_fog, m_particle_add}}, img_p_full, 1.25f, false, false, false, &env_add, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_graph_add}}, img_g_full, 1.25f, false, false, false, &env_add, 1, &warm_toward));
        JAGE_CHECK(close(Harness::at(img_p_full, 16, 16), {0.0f, 0.0f, 0.0f}, 1e-3f, "additive particle full fog"));
        JAGE_CHECK(close(Harness::at(img_g_full, 16, 16), {0.0f, 0.0f, 0.0f}, 1e-3f, "additive graph full fog"));

        env_add.fog_start = 10.0f;
        env_add.fog_end = 110.0f;
        const float vis_mid = std::clamp((env_add.fog_end - (60.0f - 0.1f)) / (env_add.fog_end - env_add.fog_start), 0.0f, 1.0f);
        const std::vector<float> want_add_mid = {add_base[0] * vis_mid, add_base[1] * vis_mid, add_base[2] * vis_mid};
        std::vector<float> img_p_mid, img_g_mid;
        JAGE_CHECK(h.render({{plate_full_fog, m_particle_add}}, img_p_mid, 1.25f, false, false, false, &env_add, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_graph_add}}, img_g_mid, 1.25f, false, false, false, &env_add, 1, &warm_toward));
        JAGE_CHECK(close(Harness::at(img_p_mid, 16, 16), want_add_mid, 1e-2f, "additive particle mid fog"));
        JAGE_CHECK(close(Harness::at(img_g_mid, 16, 16), want_add_mid, 1e-2f, "additive graph mid fog"));

        // 5. Non-medium FrameOverride resets fog_height_scale and fog_sun_inscatter so neither leaks from Environment
        std::uint32_t m_fog_linear_probe = 0;
        {
            G pg;
            json::Object s;
            s.emplace_back("function", json::Value("ProbeFogLinear"));
            s.emplace_back("source_type", json::Value("string"));
            s.emplace_back("body", json::Value("Out = float3(gCamera.fog_linear.x, gCamera.fog_linear.y, 0.0);"));
            s.emplace_back("inputs", json::Value(json::Array{}));
            json::Array outs;
            { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.emplace_back(std::move(o)); }
            s.emplace_back("outputs", json::Value(std::move(outs)));
            const std::string cf = pg.node("CustomFunction", json::Value(std::move(s)));
            pg.out(cf, 0);
            pg.g.target.fog = false;
            m_fog_linear_probe = h.material(pg.g);
        }
        rn::Environment env_ov_dirty;
        env_ov_dirty.ambient_mode = rn::AmbientMode::Flat;
        env_ov_dirty.ambient_intensity = 0.0f;
        env_ov_dirty.fog = true;
        env_ov_dirty.fog_mode = rn::FogMode::Linear;
        env_ov_dirty.fog_height_scale = 20.0f;
        env_ov_dirty.fog_sun_inscatter = k;
        env_ov_dirty.fog_sun_anisotropy = g;
        rn::Environment env_ov_clean = env_ov_dirty;
        env_ov_clean.fog_height_scale = 0.0f;
        env_ov_clean.fog_sun_inscatter = 0.0f;

        rn::FrameOverride ov;
        ov.active = true;
        ov.fog = true;
        ov.fog_medium = false;
        ov.fog_color[0] = fog_col[0]; ov.fog_color[1] = fog_col[1]; ov.fog_color[2] = fog_col[2];
        ov.fog_density = 0.05f;
        h.renderer->set_frame_override(ov);
        std::vector<float> img_ov_dirty_b, img_ov_clean_b, img_ov_dirty_n, img_ov_clean_n, img_ov_probe;
        JAGE_CHECK(h.render({{plate_full_fog, m_unlit_builtin}}, img_ov_dirty_b, 1.25f, false, false, false, &env_ov_dirty, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_unlit_builtin}}, img_ov_clean_b, 1.25f, false, false, false, &env_ov_clean, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_fog_node}}, img_ov_dirty_n, 1.25f, false, false, false, &env_ov_dirty, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_fog_node}}, img_ov_clean_n, 1.25f, false, false, false, &env_ov_clean, 1, &warm_toward));
        JAGE_CHECK(h.render({{plate_full_fog, m_fog_linear_probe}}, img_ov_probe, 1.25f, false, false, false, &env_ov_dirty, 1, &warm_toward));
        h.renderer->set_frame_override({});
        JAGE_CHECK(img_ov_dirty_b.size() == img_ov_clean_b.size() && std::memcmp(img_ov_dirty_b.data(), img_ov_clean_b.data(), img_ov_dirty_b.size() * sizeof(float)) == 0);
        JAGE_CHECK(img_ov_dirty_n.size() == img_ov_clean_n.size() && std::memcmp(img_ov_dirty_n.data(), img_ov_clean_n.data(), img_ov_dirty_n.size() * sizeof(float)) == 0);
        JAGE_CHECK(close(Harness::at(img_ov_probe, 16, 16), {0.0f, 0.0f, 0.0f}, 1e-6f, "non-medium FrameOverride zeroes fog_linear.xy"));
    }
}

JAGE_TEST(shadergraphrender, uv2_and_uv3_render_on_static_instanced_skinned_and_runtime_meshes) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    const Placement place{{0, 0, 0}, 0, 4};

    auto make_uv_mat = [&](int channel) {
        G g;
        g.out(g.node("UV", setting("channel", json::Value(static_cast<std::int64_t>(channel)))), 0);
        return h.material(g.g);
    };
    const std::uint32_t mat_uv2 = make_uv_mat(2), mat_uv3 = make_uv_mat(3);
    // Vertex-stage UV2: shifts object-space X by UV2.x and renders solid white
    std::uint32_t mat_vtx_uv2 = 0;
    {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("object")));
        const std::string uv2 = g.node("UV", setting("channel", json::Value(static_cast<std::int64_t>(2))));
        const std::string split = g.node("Split"), comb = g.node("Combine"), add = g.node("Add");
        g.link(uv2, 0, split, 0);
        g.link(split, 1, comb, 0);
        g.set(comb, 1, arr({0})); g.set(comb, 2, arr({0})); g.set(comb, 3, arr({0}));
        g.link(pos, 0, add, 0); g.link(comb, 5, add, 1);
        std::string vpos;
        for (const std::string& b : g.g.vertex_blocks) if (g.g.find_node(b)->setting("descriptor") == "VertexDescription.Position") vpos = b;
        JAGE_CHECK(!vpos.empty());
        g.link(add, 2, vpos, 0);
        g.set(g.block("SurfaceDescription.BaseColor"), 0, arr({1, 1, 1}));
        mat_vtx_uv2 = h.material(g.g);
    }

    auto make_quad = [](bool with_uv23, jage::assets::Vec2 u2, jage::assets::Vec2 u3) {
        jage::assets::MeshPrimitive p;
        p.positions = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
        p.normals.assign(4, {0, 0, 1});
        p.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        p.uv1 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        if (with_uv23) { p.uv2.assign(4, u2); p.uv3.assign(4, u3); }
        p.indices = {0, 1, 2, 0, 2, 3};
        p.bounds_min = {-0.5f, -0.5f, -0.01f};
        p.bounds_max = {0.5f, 0.5f, 0.01f};
        jage::assets::generate_tangents(p);
        return p;
    };

    // 1. Mesh without UV2/UV3: zero extra vertex cost and reads (0, 0, 0) cleanly
    const jage::assets::MeshPrimitive plain_prim = make_quad(false, {}, {});
    jage::assets::MeshBlob plain_blob;
    plain_blob.lods.push_back({plain_prim, 0.0f, 1.0f});
    const auto plain_prep = rn::MeshStore::prepare(plain_blob);
    JAGE_CHECK(plain_prep.size() == 1 && plain_prep[0].uv23.empty());
    const std::uint64_t plain_bytes = rn::MeshStore::upload_bytes(plain_prep);
    JAGE_CHECK(plain_bytes == 4 * sizeof(rn::GpuVertex) + 6 * sizeof(std::uint16_t));
    const std::uint32_t plain_mesh = h.renderer->meshes().add_primitive("sgr/no-uv23", plain_prim);
    const rn::GpuMesh* gm_plain = h.renderer->meshes().mesh(plain_mesh);
    JAGE_CHECK(gm_plain != nullptr && !gm_plain->lods[0].extra.valid() && gm_plain->lods[0].extra_stride == 0 && gm_plain->lods[0].extra_kind == rn::ExtraStreamKind::None);
    std::vector<float> img;
    JAGE_CHECK(h.render({{place, mat_uv2, plain_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 16, 16), {0, 0, 0}, 5e-3f, "no-uv23 uv2 reads zero"));
    JAGE_CHECK(h.render({{place, mat_uv3, plain_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 16, 16), {0, 0, 0}, 5e-3f, "no-uv23 uv3 reads zero"));

    // 2. Static mesh with UV2/UV3
    const jage::assets::MeshPrimitive uv_prim = make_quad(true, {0.25f, 0.75f}, {0.60f, 0.20f});
    jage::assets::MeshBlob uv_blob;
    uv_blob.lods.push_back({uv_prim, 0.0f, 1.0f});
    const auto uv_prep = rn::MeshStore::prepare(uv_blob);
    JAGE_CHECK(uv_prep.size() == 1 && uv_prep[0].uv23.size() == 4);
    JAGE_CHECK(rn::MeshStore::upload_bytes(uv_prep) == plain_bytes + 4 * sizeof(rn::GpuUv23));
    const std::uint32_t uv_mesh = h.renderer->meshes().add_primitive("sgr/with-uv23", uv_prim);
    const rn::GpuMesh* gm_uv = h.renderer->meshes().mesh(uv_mesh);
    JAGE_CHECK(gm_uv != nullptr && gm_uv->lods[0].extra.valid() && gm_uv->lods[0].extra_stride == sizeof(rn::GpuUv23) && gm_uv->lods[0].extra_kind == rn::ExtraStreamKind::Uv23);
    JAGE_CHECK(h.render({{place, mat_uv2, uv_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 16, 16), {0.25f, 0.75f, 0.0f}, 5e-3f, "static uv2"));
    JAGE_CHECK(h.render({{place, mat_uv3, uv_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 16, 16), {0.60f, 0.20f, 0.0f}, 5e-3f, "static uv3"));

    // 3. Instanced draw: two MeshRenderers sharing uv_mesh and mat_uv2 batch into one bucket
    JAGE_CHECK(h.render({{{{ -1.2f, 0, 0}, 0, 2}, mat_uv2, uv_mesh}, {{{ 1.2f, 0, 0}, 0, 2}, mat_uv2, uv_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 8, 16), {0.25f, 0.75f, 0.0f}, 5e-3f, "instanced uv2 left"));
    JAGE_CHECK(close(Harness::at(img, 24, 16), {0.25f, 0.75f, 0.0f}, 5e-3f, "instanced uv2 right"));
    bool saw_instanced = false;
    for (const rn::Bucket& b : h.renderer->buckets()) if (b.mesh == uv_mesh && b.instance_count == 2) saw_instanced = true;
    JAGE_CHECK(saw_instanced);

    // 4. Vertex-stage UV2 shifts a unit quad (uv2.x = 0.5, scale = 2) from [-1, 1] to [0, 2]
    const std::uint32_t shift_mesh = h.renderer->meshes().add_primitive("sgr/vtx-uv2", make_quad(true, {0.5f, 0.0f}, {0.0f, 0.0f}));
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 2}, mat_vtx_uv2, shift_mesh}}, img));
    JAGE_CHECK(close(Harness::at(img, 10, 16), {0.0f, 0.0f, 0.0f}, 5e-3f, "vtx uv2 left uncovered"));
    JAGE_CHECK(close(Harness::at(img, 22, 16), {1.0f, 1.0f, 1.0f}, 5e-3f, "vtx uv2 right covered"));

    // 5. Skinned mesh with UV2/UV3, plus live re-bind (with new UV2 and without UV2) keeping valid extra stream on the same entity
    {
        auto make_skin_blob = [&](bool with_uv23, jage::assets::Vec2 uv2, jage::assets::Vec2 uv3) {
            jage::assets::MeshBlob blob;
            jage::assets::LodLevel lod;
            lod.mesh = make_quad(with_uv23, uv2, uv3);
            lod.mesh.joints.assign(16, 0);
            lod.mesh.weights.assign(16, 0.0f);
            for (std::size_t v = 0; v < 4; ++v) lod.mesh.weights[v * 4] = 1.0f;
            blob.lods.push_back(std::move(lod));
            return blob;
        };
        const jage::assets::Mat4 inv[1] = {};
        const std::uint64_t skin_asset = 7772009ull;
        h.renderer->bind_mesh(skin_asset, plain_mesh);
        JAGE_CHECK(h.renderer->bind_skin(skin_asset, make_skin_blob(true, {0.30f, 0.80f}, {0.70f, 0.15f}), inv));
        h.renderer->set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.empty()) return false; bones[0] = rn::Mat4::identity(); return true; });
        JAGE_CHECK(h.render({{place, mat_uv2, 0, skin_asset, true}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.30f, 0.80f, 0.0f}, 5e-3f, "skinned uv2"));
        // Re-bind the same asset while the skinned entity stays live (vertex_count <= capacity): inst.lod must refresh extra stream
        JAGE_CHECK(h.renderer->bind_skin(skin_asset, make_skin_blob(true, {0.82f, 0.22f}, {0.10f, 0.90f}), inv));
        rn::RenderSettings rs;
        rs.width = rs.height = kSize; rs.msaa = 1; rs.shadows = false;
        std::string rerr;
        for (int f = 0; f < 4; ++f) JAGE_CHECK(h.renderer->render_to_float(h.world, rs, img, rerr));
        JAGE_CHECK(h.renderer->device().gpu_errors() == 0);
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.82f, 0.22f, 0.0f}, 5e-3f, "rebound skinned uv2"));
        // Re-bind without UV2/UV3 then back with UV2/UV3 on the same live entity
        JAGE_CHECK(h.renderer->bind_skin(skin_asset, make_skin_blob(false, {0.0f, 0.0f}, {0.0f, 0.0f}), inv));
        for (int f = 0; f < 4; ++f) JAGE_CHECK(h.renderer->render_to_float(h.world, rs, img, rerr));
        JAGE_CHECK(h.renderer->device().gpu_errors() == 0);
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.0f, 0.0f, 0.0f}, 5e-3f, "rebound skinned without uv2"));
        JAGE_CHECK(h.renderer->bind_skin(skin_asset, make_skin_blob(true, {0.15f, 0.88f}, {0.55f, 0.45f}), inv));
        for (int f = 0; f < 4; ++f) JAGE_CHECK(h.renderer->render_to_float(h.world, rs, img, rerr));
        JAGE_CHECK(h.renderer->device().gpu_errors() == 0);
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.15f, 0.88f, 0.0f}, 5e-3f, "rebound skinned uv2 again"));
        JAGE_CHECK(h.render({{place, mat_uv3, 0, skin_asset, true}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.55f, 0.45f, 0.0f}, 5e-3f, "skinned uv3"));
        h.renderer->set_pose_source({});
    }

    // 6. Unpacked runtime DynamicMesh with set_uvs(2) and set_uvs(3)
    {
        const std::uint64_t dyn_id = h.renderer->create_mesh("sgr/dyn-uv23");
        rn::DynamicMesh& dm = *h.renderer->dynamic_mesh(dyn_id);
        const jage::schema::Vec3 pos[4] = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.5f, 0.5f, 0}, {-0.5f, 0.5f, 0}};
        const jage::schema::Vec3 nrm[4] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
        const jage::schema::Vec2 u2[4] = {{0.40f, 0.55f}, {0.40f, 0.55f}, {0.40f, 0.55f}, {0.40f, 0.55f}};
        const jage::schema::Vec2 u3[4] = {{0.85f, 0.35f}, {0.85f, 0.35f}, {0.85f, 0.35f}, {0.85f, 0.35f}};
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        JAGE_CHECK(dm.set_positions(pos) && dm.set_normals(nrm) && dm.set_uvs(2, u2) && dm.set_uvs(3, u3) && dm.set_indices(idx));
        JAGE_CHECK(h.render({{place, mat_uv2, 0, dyn_id}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.40f, 0.55f, 0.0f}, 5e-3f, "dynamic uv2"));
        JAGE_CHECK(h.render({{place, mat_uv3, 0, dyn_id}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.85f, 0.35f, 0.0f}, 5e-3f, "dynamic uv3"));
        JAGE_CHECK(h.renderer->destroy_mesh(dyn_id));
    }

    // 7. Packed runtime DynamicMesh with TexCoord2 and TexCoord3 in its interleaved stream
    {
        struct PackedUv23 { float px, py, pz, nx, ny, nz, u2, v2, u3, v3; };
        const rn::VertexElement layout[] = {
            {rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3},
            {rn::VertexAttribute::Normal, rn::VertexFormat::Float32, 3},
            {rn::VertexAttribute::TexCoord2, rn::VertexFormat::Float32, 2},
            {rn::VertexAttribute::TexCoord3, rn::VertexFormat::Float32, 2},
        };
        const PackedUv23 verts[4] = {
            {-0.5f, -0.5f, 0, 0, 0, 1, 0.18f, 0.62f, 0.91f, 0.27f},
            { 0.5f, -0.5f, 0, 0, 0, 1, 0.18f, 0.62f, 0.91f, 0.27f},
            { 0.5f,  0.5f, 0, 0, 0, 1, 0.18f, 0.62f, 0.91f, 0.27f},
            {-0.5f,  0.5f, 0, 0, 0, 1, 0.18f, 0.62f, 0.91f, 0.27f},
        };
        const std::uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        const std::uint64_t pack_id = h.renderer->create_mesh("sgr/packed-uv23");
        rn::DynamicMesh& dm = *h.renderer->dynamic_mesh(pack_id);
        JAGE_CHECK(dm.set_vertex_stream(layout, 4, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(verts), sizeof(verts))));
        JAGE_CHECK(dm.set_indices(idx));
        JAGE_CHECK(h.render({{place, mat_uv2, 0, pack_id}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.18f, 0.62f, 0.0f}, 5e-3f, "packed uv2"));
        JAGE_CHECK(h.render({{place, mat_uv3, 0, pack_id}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.91f, 0.27f, 0.0f}, 5e-3f, "packed uv3"));
        JAGE_CHECK(h.renderer->destroy_mesh(pack_id));
    }
}

// A capped Lit graph under fog_display_mix keeps its share in display encoding, as the uncapped fog mixes there.
JAGE_TEST(shadergraphrender, lit_fog_max_caps_display_encoded_linear_fog) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph lit fog_max in display encoding")) return;
    const Placement place{{0, 0, -25.0f}, 0, 40};  // view depth 30, 29.9 past the near plane
    const float grey = 0.5f, cap = 0.25f;
    const std::array<float, 3> fog_col = {0.1f, 0.4f, 0.9f};
    auto graph = [&](bool additive) {
        sg::Graph g = sg::new_graph(additive ? "fogmax-display-add" : "fogmax-display", sg::TargetMaterial::Lit);
        std::string err;
        auto block = [&](std::string_view d) {
            for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b;
            std::string id;
            JAGE_CHECK(sg::add_block(g, d, id, err));
            return id;
        };
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g, "workflow", json::Value("specular"), err));
        JAGE_CHECK(sg::set_target(g, "fog_max", json::Value(static_cast<double>(cap)), err));
        if (additive) {
            JAGE_CHECK(sg::set_target(g, "surface", json::Value("transparent"), err));
            JAGE_CHECK(sg::set_target(g, "alpha_mode", json::Value("additive"), err));
            JAGE_CHECK(sg::set_target(g, "preserve_specular", json::Value(false), err));
            JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Alpha"), 0, arr({1.0f}), err));
        }
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Smoothness"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Occlusion"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g, block("SurfaceDescription.Emission"), 0, arr({grey, grey, grey}), err));
        return h.material(g);
    };
    rn::Environment env;
    env.ambient_mode = rn::AmbientMode::Flat;
    env.ambient_sky_color = {0, 0, 0, 1};
    env.ambient_intensity = 0.0f;
    env.fog_mode = rn::FogMode::Linear;
    env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
    env.fog_start = 9.9f;
    env.fog_end = 49.9f;
    // half of the surface is left by the fog, the cap leaves three quarters
    const float visible = (env.fog_end - 29.9f) / (env.fog_end - env.fog_start), keep = std::max(visible, 1.0f - cap);
    JAGE_CHECK(visible < 0.6f);
    for (const bool additive : {false, true}) {
        const std::uint32_t material = graph(additive);
        rn::Environment clear = env, linear = env, display = env;
        linear.fog = display.fog = true;
        display.fog_display_mix = true;
        std::vector<float> img_clear, img_linear, img_display;
        JAGE_CHECK(h.render({{place, material}}, img_clear, 1.25f, false, false, false, &clear));
        JAGE_CHECK(h.render({{place, material}}, img_linear, 1.25f, false, false, false, &linear));
        JAGE_CHECK(h.render({{place, material}}, img_display, 1.25f, false, false, false, &display));
        const auto c = Harness::at(img_clear, 16, 16), l = Harness::at(img_linear, 16, 16), d = Harness::at(img_display, 16, 16);
        std::vector<float> want_linear(3), want_display(3);
        for (std::size_t i = 0; i < 3; ++i) {
            const float f = additive ? 0.0f : fog_col[i];
            want_linear[i] = f + (c[i] - f) * keep;
            want_display[i] = display_decode(display_encode(f) + (display_encode(c[i]) - display_encode(f)) * keep);
        }
        const float levels_linear = display_levels(l, want_linear), levels_display = display_levels(d, want_display);
        const bool holds = levels_linear <= 1.0f && levels_display <= 1.0f && display_levels(d, want_linear) > 4.0f;
        if (!holds) std::printf("    %s: linear (%g %g %g) %g levels off, display (%g %g %g) %g levels off\n", additive ? "additive" : "opaque", static_cast<double>(l[0]), static_cast<double>(l[1]), static_cast<double>(l[2]),
                                static_cast<double>(levels_linear), static_cast<double>(d[0]), static_cast<double>(d[1]), static_cast<double>(d[2]), static_cast<double>(levels_display));
        JAGE_CHECK(holds);
    }
}

JAGE_TEST(shadergraphrender, lit_fog_max_caps_every_fog_mode_and_preserves_default_bit_identity) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph lit fog_max")) return;

    auto block_of = [](sg::Graph& g, std::string_view d) {
        std::string err;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == d) return b;
        std::string id;
        JAGE_CHECK(sg::add_block(g, d, id, err));
        return id;
    };

    const std::array<float, 3> fog_col = {0.1f, 0.4f, 0.9f};
    const std::array<float, 3> base = {0.8f, 0.2f, 0.1f};

    // 1. Active partial-fog bit-identity for default fog_max = 1.0 across all 4 fog modes (opaque and additive).
    // Power-of-two view_depth = 16.0 m (z = -11 with camera at z = 5), Smoothness = 0, Occlusion = 0, preserve_specular = false.
    {
        const Placement mid_place{{0, 0, -11.0f}, 0, 40};
        auto make_pair = [&](bool additive) -> std::pair<std::uint32_t, std::uint32_t> {
            std::string err;
            sg::Graph gl = sg::new_graph(additive ? "fogmax-id-lit-add" : "fogmax-id-lit", sg::TargetMaterial::Lit);
            JAGE_CHECK(sg::set_target(gl, "render_face", json::Value("both"), err));
            JAGE_CHECK(sg::set_target(gl, "workflow", json::Value("specular"), err));
            if (additive) {
                JAGE_CHECK(sg::set_target(gl, "surface", json::Value("transparent"), err));
                JAGE_CHECK(sg::set_target(gl, "alpha_mode", json::Value("additive"), err));
                JAGE_CHECK(sg::set_target(gl, "preserve_specular", json::Value(false), err));
                JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.Alpha"), 0, arr({1.0f}), err));
            }
            JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
            JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
            JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.Smoothness"), 0, arr({0}), err));
            JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.Occlusion"), 0, arr({0}), err));
            JAGE_CHECK(sg::set_input(gl, block_of(gl, "SurfaceDescription.Emission"), 0, arr({base[0], base[1], base[2]}), err));

            G gu;
            JAGE_CHECK(sg::set_target(gu.g, "fog", json::Value(true), err));
            if (additive) {
                JAGE_CHECK(sg::set_target(gu.g, "surface", json::Value("transparent"), err));
                JAGE_CHECK(sg::set_target(gu.g, "alpha_mode", json::Value("additive"), err));
                JAGE_CHECK(sg::set_input(gu.g, block_of(gu.g, "SurfaceDescription.Alpha"), 0, arr({1.0f}), err));
            }
            const std::string c = gu.node("Combine");
            gu.set(c, 0, sg::float_value(base[0]));
            gu.set(c, 1, sg::float_value(base[1]));
            gu.set(c, 2, sg::float_value(base[2]));
            gu.out(c, 5);
            return {h.material(gl), h.material(gu.g)};
        };

        const auto [lit_op, unlit_op] = make_pair(false);
        const auto [lit_add, unlit_add] = make_pair(true);
        for (int mode = 1; mode <= 4; ++mode) {
            rn::Environment env;
            env.ambient_mode = rn::AmbientMode::Flat;
            env.ambient_intensity = 0.0f;
            env.fog = true;
            env.fog_mode = mode == 1 ? rn::FogMode::Linear : mode == 2 ? rn::FogMode::Exponential : rn::FogMode::ExponentialSquared;
            env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
            env.fog_start = 0.0f;
            env.fog_end = 32.0f;
            env.fog_density = 0.04f;

            if (mode == 4) {
                rn::FrameOverride ov;
                ov.active = true;
                ov.fog = true;
                ov.fog_medium = true;
                ov.fog_color[0] = fog_col[0]; ov.fog_color[1] = fog_col[1]; ov.fog_color[2] = fog_col[2];
                ov.fog_air[3] = 0.04f;
                ov.exposure_ev100 = h.ev100;
                h.renderer->set_frame_override(ov);
            }
            for (const int form : {0, 1, 2, 3}) {
                // forms 2 and 3: linear fog mixed in display encoding
                if (form >= 2 && mode != 1) continue;
                const bool additive = (form & 1) != 0;
                env.fog_display_mix = form >= 2;
                const std::uint32_t ml = additive ? lit_add : lit_op;
                const std::uint32_t mu = additive ? unlit_add : unlit_op;
                std::vector<float> fl, fu;
                JAGE_CHECK(h.render({{mid_place, ml}}, fl, 1.25f, false, false, false, &env));
                rn::RenderSettings rs;
                rs.width = rs.height = kSize; rs.msaa = 1; rs.shadows = false; rs.post = false;
                std::vector<std::uint8_t> bl, bu;
                std::string rerr;
                JAGE_CHECK(h.renderer->render_to_image(h.world, rs, bl, rerr));

                JAGE_CHECK(h.render({{mid_place, mu}}, fu, 1.25f, false, false, false, &env));
                JAGE_CHECK(h.renderer->render_to_image(h.world, rs, bu, rerr));

                JAGE_CHECK(fl.size() == fu.size() && std::memcmp(fl.data(), fu.data(), fl.size() * sizeof(float)) == 0);
                JAGE_CHECK(bl == bu);
            }
            if (mode == 4) h.renderer->set_frame_override({});
        }
    }

    // 2. Lit quad beyond full fog (z = -55, view_depth = 60 m): fog_max = 0.85 keeps 15% of lit colour in every mode.
    {
        const Placement far_place{{0, 0, -55.0f}, 0, 120};
        const Harness::SunLight front_sun{0.0f, 0.0f, {1.0f, 1.0f, 1.0f, 1.0f}};
        std::string err;
        sg::Graph g_lit = sg::new_graph("fogmax-lit-opaque", sg::TargetMaterial::Lit);
        JAGE_CHECK(sg::set_target(g_lit, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_input(g_lit, block_of(g_lit, "SurfaceDescription.BaseColor"), 0, arr({0.9f, 0.25f, 0.1f}), err));
        JAGE_CHECK(sg::set_input(g_lit, block_of(g_lit, "SurfaceDescription.Metallic"), 0, arr({0.0f}), err));
        JAGE_CHECK(sg::set_input(g_lit, block_of(g_lit, "SurfaceDescription.Smoothness"), 0, arr({0.2f}), err));
        JAGE_CHECK(sg::set_input(g_lit, block_of(g_lit, "SurfaceDescription.Occlusion"), 0, arr({0.0f}), err));

        sg::Graph g_add = sg::new_graph("fogmax-lit-add", sg::TargetMaterial::Lit);
        JAGE_CHECK(sg::set_target(g_add, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_add, "workflow", json::Value("specular"), err));
        JAGE_CHECK(sg::set_target(g_add, "surface", json::Value("transparent"), err));
        JAGE_CHECK(sg::set_target(g_add, "alpha_mode", json::Value("additive"), err));
        JAGE_CHECK(sg::set_target(g_add, "preserve_specular", json::Value(false), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.BaseColor"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.Specular"), 0, arr({0, 0, 0}), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.Smoothness"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.Occlusion"), 0, arr({0}), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.Emission"), 0, arr({0.8f, 0.4f, 0.2f}), err));
        JAGE_CHECK(sg::set_input(g_add, block_of(g_add, "SurfaceDescription.Alpha"), 0, arr({1.0f}), err));

        const std::uint32_t m_full = h.material(g_lit, setting("fog_max", json::Value(1.0)));
        const std::uint32_t m_cap85 = h.material(g_lit, setting("fog_max", json::Value(0.85)));
        const std::uint32_t m_cap0 = h.material(g_lit, setting("fog_max", json::Value(0.0)));
        const std::uint32_t m_add85 = h.material(g_add, setting("fog_max", json::Value(0.85)));

        // Measure unfogged lit colour for opaque and additive controls.
        rn::Environment env_clear;
        env_clear.ambient_mode = rn::AmbientMode::Flat;
        env_clear.ambient_intensity = 0.0f;
        env_clear.fog = false;
        std::vector<float> img_lit_clear, img_add_clear;
        JAGE_CHECK(h.render({{far_place, m_full}}, img_lit_clear, 1.25f, false, false, false, &env_clear, 1, &front_sun));
        JAGE_CHECK(h.render({{far_place, m_add85}}, img_add_clear, 1.25f, false, false, false, &env_clear, 1, &front_sun));
        const auto lit_px = Harness::at(img_lit_clear, 16, 16);
        const auto add_px = Harness::at(img_add_clear, 16, 16);
        JAGE_CHECK(lit_px[0] > 0.3f && add_px[0] > 0.5f);

        const char* mode_names[4] = {"linear", "exp", "exp2", "weather-medium"};
        for (int mode = 1; mode <= 4; ++mode) {
            rn::Environment env;
            env.ambient_mode = rn::AmbientMode::Flat;
            env.ambient_intensity = 0.0f;
            env.fog = true;
            env.fog_mode = mode == 1 ? rn::FogMode::Linear : mode == 2 ? rn::FogMode::Exponential : rn::FogMode::ExponentialSquared;
            env.fog_color = {fog_col[0], fog_col[1], fog_col[2], 1.0f};
            env.fog_start = 0.0f;
            env.fog_end = 10.0f;
            env.fog_density = 0.5f;

            if (mode == 4) {
                rn::FrameOverride ov;
                ov.active = true;
                ov.fog = true;
                ov.fog_medium = true;
                ov.fog_color[0] = fog_col[0]; ov.fog_color[1] = fog_col[1]; ov.fog_color[2] = fog_col[2];
                ov.fog_air[3] = 0.5f;
                ov.fog_zone_count = 1;
                ov.fog_zone_base = 0.0f;
                ov.fog_zones[0].centre[2] = -25.0f;
                ov.fog_zones[0].axis_x[3] = 200.0f;
                ov.fog_zones[0].axis_z[3] = 20.0f;
                ov.fog_zones[0].extent[0] = 200.0f; ov.fog_zones[0].extent[1] = 2.0f;
                ov.fog_zones[0].values[0] = 0.5f;
                ov.exposure_ev100 = h.ev100;
                h.renderer->set_frame_override(ov);
            }

            std::vector<float> img_100, img_85, img_0, img_a85;
            JAGE_CHECK(h.render({{far_place, m_full}}, img_100, 1.25f, false, false, false, &env, 1, &front_sun));
            JAGE_CHECK(h.render({{far_place, m_cap85}}, img_85, 1.25f, false, false, false, &env, 1, &front_sun));
            JAGE_CHECK(h.render({{far_place, m_cap0}}, img_0, 1.25f, false, false, false, &env, 1, &front_sun));
            JAGE_CHECK(h.render({{far_place, m_add85}}, img_a85, 1.25f, false, false, false, &env, 1, &front_sun));

            const std::vector<float> want_100 = {fog_col[0], fog_col[1], fog_col[2]};
            const std::vector<float> want_85 = {
                0.15f * lit_px[0] + 0.85f * fog_col[0],
                0.15f * lit_px[1] + 0.85f * fog_col[1],
                0.15f * lit_px[2] + 0.85f * fog_col[2],
            };
            const std::vector<float> want_0 = {lit_px[0], lit_px[1], lit_px[2]};
            const std::vector<float> want_a85 = {0.15f * add_px[0], 0.15f * add_px[1], 0.15f * add_px[2]};
            JAGE_CHECK(close(Harness::at(img_100, 16, 16), want_100, 1e-2f, mode_names[mode - 1]));
            JAGE_CHECK(close(Harness::at(img_85, 16, 16), want_85, 1e-2f, mode_names[mode - 1]));
            JAGE_CHECK(close(Harness::at(img_0, 16, 16), want_0, 1e-2f, mode_names[mode - 1]));
            JAGE_CHECK(close(Harness::at(img_a85, 16, 16), want_a85, 1e-2f, mode_names[mode - 1]));

            if (mode == 4) h.renderer->set_frame_override({});
        }
    }

    // 3. Per-backend "own" reference pin (2x2 grid: Linear, Exp, Exp2, Weather medium; left fog_max = 1.0, right fog_max = 0.85).
    {
        std::vector<std::uint8_t> grid_px, ref;
        std::string err;
        JAGE_CHECK(rn::render_shadergraph_fog_max_grid(*h.renderer, grid_px, err));
        if (!grid_px.empty()) {
            const std::string file = std::string(JAGE_RENDERER_REFS) + "/" + rn::shadergraph_fog_max_reference_name(h.dev->capabilities().backend);
            if (jage::test::load_reference(file, grid_px, ref, true)) {
                const std::size_t off = jage::rhi::compare_reference(grid_px, ref, 1);
                if (off != 0) jage::test::keep_actual(file, grid_px);
                JAGE_CHECK(off == 0u);
            }
        }
        JAGE_CHECK(h.dev->gpu_errors() == 0);
    }
}

namespace {
// The fill scene of the graph cases: a plane under a slab, a red sun overhead, a green fill from the side.
struct FillGraphs {
    Harness& h;
    std::uint32_t plane = 0, cube = 0, caster_mat = 0;
    bool tilted_card = false, low_forms = false;
    bool lamp = false;  // a point light 4 m over the card in the sun's place
    FillGraphs(Harness& harness, const std::string& tag) : h(harness) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        plane = h.renderer->meshes().add_primitive("sgr/dir-fill-plane-" + tag, rn::make_plane(1, 1));
        cube = h.renderer->meshes().add_primitive("sgr/dir-fill-caster-" + tag, rn::make_cube(1));
        rn::GpuMaterial cm;
        cm.sampler = h.renderer->textures().sampler();
        caster_mat = h.renderer->materials().add("sgr/dir-fill-caster-mat-" + tag, cm, "Lit", false, false);
    }
    std::uint32_t lit() {
        sg::Graph lit_g = sg::new_graph("dir-fill-lit", sg::TargetMaterial::Lit);
        std::string col_id, smooth_id, err;
        JAGE_CHECK(sg::add_node(lit_g, "Color", 0, 0, setting("color", arr({0.7f, 0.7f, 0.7f, 1.0f})), col_id, err));
        JAGE_CHECK(sg::add_node(lit_g, "Slider", 0, 0, setting("value", json::Value(0.0)), smooth_id, err));
        for (const std::string& b : lit_g.fragment_blocks) {
            const std::string d = lit_g.find_node(b)->setting("descriptor");
            if (d == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(lit_g, col_id, 0, b, 0, err));
            if (d == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(lit_g, smooth_id, 0, b, 0, err));
        }
        return h.material(lit_g);
    }
    // an Unlit graph whose colour is a Custom Function of the world position and normal
    std::uint32_t custom(const char* fn, const char* body) {
        G g;
        const std::string pos = g.node("Position", setting("space", json::Value("world")));
        const std::string nrm = g.node("NormalVector", setting("space", json::Value("world")));
        json::Object s;
        s.emplace_back("function", json::Value(fn));
        s.emplace_back("source_type", json::Value("string"));
        s.emplace_back("body", json::Value(body));
        json::Array ins;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{0})); o.emplace_back("name", json::Value("PositionWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{1})); o.emplace_back("name", json::Value("NormalWS")); o.emplace_back("type", json::Value("vector3")); ins.emplace_back(std::move(o)); }
        s.emplace_back("inputs", json::Value(std::move(ins)));
        json::Array outs;
        { json::Object o; o.emplace_back("id", json::Value(std::int64_t{2})); o.emplace_back("name", json::Value("Out")); o.emplace_back("type", json::Value("vector3")); outs.emplace_back(std::move(o)); }
        s.emplace_back("outputs", json::Value(std::move(outs)));
        const std::string cf = g.node("CustomFunction", json::Value(std::move(s)));
        g.link(pos, 0, cf, 0);
        g.link(nrm, 0, cf, 1);
        g.out(cf, 2);
        return h.material(g.g);
    }
    // a 64 x 64 float frame from above (from below when backlit); the samples lie under the slab and beside it
    void run(std::uint32_t mat, std::uint64_t id_base, bool use_main, bool fill_shadows, float strength, std::uint32_t sun_layers, std::uint32_t plane_layers, bool backlit, std::array<float, 3>& sh_out, std::array<float, 3>& lit_out, std::vector<float>* frame = nullptr) {
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        jage::ecs::World w;
        const jage::ecs::Entity env_e = w.create(env_types);
        rn::Environment* env = w.get<rn::Environment>(env_e);
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
        auto place = [&](std::uint64_t mid, std::uint32_t mesh, std::uint64_t mat_id, std::uint32_t mat_idx, const jage::schema::Vec3& p, const jage::schema::Vec3& scale, std::uint32_t layers, rn::ShadowCastingMode cast) {
            const jage::ecs::Entity e = w.create(mesh_types);
            w.get<jage::scene::Transform>(e)->position = p; w.get<jage::scene::Transform>(e)->scale = scale;
            rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
            mr->mesh.id = mid; mr->material.id = mat_id; mr->layers = layers;
            mr->receive_shadows = true; mr->shadow_casting_mode = cast;
            h.renderer->bind_mesh(mr->mesh.id, mesh);
            h.renderer->bind_material(mr->material.id, mat_idx);
            return e;
        };
        const auto receiver = place(id_base + 1, plane, id_base + 50, mat, {0.0f, 0.0f, 0.0f}, {10.0f, 1.0f, 10.0f}, plane_layers, rn::ShadowCastingMode::Off);
        if (tilted_card) {
            w.get<jage::scene::Transform>(receiver)->rotation = rn::quat_from_euler_degrees(80, 0, 0);
            place(id_base + 3, cube, id_base + 51, caster_mat, {0, -0.51f, 0}, {10, 1, 10}, plane_layers, rn::ShadowCastingMode::ShadowsOnly);
        }
        place(id_base + 2, cube, id_base + 51, caster_mat, {-2.5f, 2.0f, 0.0f}, {3.0f, 0.4f, 3.0f}, 0xFFFFFFFFu, rn::ShadowCastingMode::ShadowsOnly);
        const jage::ecs::Entity sun_e = w.create(light_types);
        w.get<jage::scene::Transform>(sun_e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* sun = w.get<rn::Light>(sun_e);
        sun->kind = rn::LightKind::Directional; sun->color = {1.0f, 0.0f, 0.0f}; rn::set_reference_intensity(*sun, 4.0f);
        sun->shadows = true; sun->shadow_strength = strength; sun->layers = sun_layers;
        if (lamp) {
            sun->kind = rn::LightKind::Point; sun->range = 20; rn::set_reference_intensity(*sun, 60.0f);
            w.get<jage::scene::Transform>(sun_e)->position = {0, 4, 0};
        }
        const jage::ecs::Entity fill_e = w.create(light_types);
        w.get<jage::scene::Transform>(fill_e)->rotation = rn::quat_from_euler_degrees(-35, 180, 0);
        rn::Light* fill = w.get<rn::Light>(fill_e);
        fill->kind = rn::LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f}; rn::set_reference_intensity(*fill, 2.0f);
        fill->shadows = fill_shadows; fill->use_main_light_shadow = use_main; fill->layers = plane_layers;
        const jage::ecs::Entity cam_e = w.create(cam_types);
        w.get<jage::scene::Transform>(cam_e)->position = {0, backlit ? -12.0f : 12.0f, 0};
        w.get<jage::scene::Transform>(cam_e)->rotation = rn::quat_from_euler_degrees(backlit ? 90.0f : -90.0f, 0, 0);
        rn::Camera* cam = w.get<rn::Camera>(cam_e);
        cam->fov = 60; cam->msaa = 1; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1}; cam->ev100 = 10;
        w.advance_tick();
        rn::RenderSettings s;
        s.width = 64; s.height = tilted_card ? 65 : 64; s.msaa = 1; s.shadows = true; s.shadow_distance = 30; s.shadow_levels = 2; s.shadow_level_resolution = 512;
        s.low_forms = low_forms;
        s.contact_shadows = rn::ContactShadowsTier::Off; s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
        std::vector<float> hdr;
        std::string error;
        JAGE_CHECK(h.renderer->render_to_float(w, s, hdr, error));
        const float* p_sh = &hdr[(32u * 64u + 20u) * 4u];
        const float* p_lit = &hdr[(32u * 64u + 43u) * 4u];
        sh_out = {p_sh[0], p_sh[1], p_sh[2]};
        lit_out = {p_lit[0], p_lit[1], p_lit[2]};
        if (frame != nullptr) *frame = hdr;
    }
};
}  // namespace

JAGE_TEST(shadergraphrender, a_closed_moving_box_has_a_local_floor_and_a_sky_lit_roof) {
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "moving ambient")) return;
    FillGraphs meshes(h, "ambient");
    G node;
    node.out(node.node("Ambient"), 0);
    const auto lit = meshes.caster_mat, graph = meshes.lit(), ambient_node = h.material(node.g);
    using jage::scene::Transform;
    using jage::schema::Vec3;
    jage::ecs::World w;
    const auto env = w.create<rn::Environment>();
    auto* sky = w.get<rn::Environment>(env);
    sky->ambient_mode = rn::AmbientMode::Flat;
    sky->ambient_sky_color = {0, 0, 1, 1};
    sky->reflection_intensity = 0;
    const auto carrier = w.create<Transform>();
    const auto eye = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(eye)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(eye)->msaa = 1;
    w.get<Transform>(eye)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    JAGE_CHECK(jage::ecs::set_parent(w, eye, carrier));
    h.renderer->bind_mesh(4001, meshes.cube);
    h.renderer->bind_material(4002, lit);
    const auto panel = [&](Vec3 p, Vec3 scale) {
        const auto e = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(e)->position = p;
        w.get<Transform>(e)->scale = scale;
        auto& mr = *w.get<rn::MeshRenderer>(e);
        mr.mesh.id = 4001;
        mr.material.id = 4002;
        JAGE_CHECK(jage::ecs::set_parent(w, e, carrier));
        return e;
    };
    const auto floor = panel({0, 0, 0}, {4, 0.1f, 4});
    panel({0, 2, 0}, {4, 0.1f, 4});
    for (float side : {-2.0f, 2.0f}) {
        panel({side, 1, 0}, {0.1f, 2, 4});
        panel({0, 1, side}, {4, 2, 0.1f});
    }
    rn::RenderSettings settings;
    settings.width = settings.height = kSize;
    settings.msaa = 1;
    settings.shadows = false;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    std::vector<float> pixels;
    float x = 0;
    const auto draw = [&](float height, int channel, int mixed = -1) {
        w.get<Transform>(eye)->position = {0, height, 0};
        w.advance_tick();
        std::string error;
        if (!h.renderer->render_to_float(w, settings, pixels, error)) {
            std::printf("    moving ambient: %s\n", error.c_str());
            JAGE_CHECK(false);
            return std::array<float, 4>{};
        }
        const auto p = Harness::at(pixels, 16, 16);
        std::printf("    at %g, eye %g: %g %g %g\n", static_cast<double>(x), static_cast<double>(height), static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2]));
        for (int k = 0; k < 3; ++k) {
            const float c = p[static_cast<std::size_t>(k)];
            JAGE_CHECK((k == channel || k == mixed) ? c > 0.08f : std::fabs(c) < 0.03f);
        }
        return p;
    };
    const float blue = draw(1, 2)[2];
    const auto baseline = pixels;
    JAGE_CHECK(w.add(carrier, jage::ecs::type_id<rn::AmbientVolume>()));
    auto* box = w.get<rn::AmbientVolume>(carrier);
    box->box_size = {3, 2, 3};
    box->box_offset = {0, 0.5f, 0};
    box->c1 = {1, 0, 0};
    box->c3 = {0, -1, 0};
    const float red = draw(1, 0)[0];
    w.get<rn::AmbientVolume>(carrier)->blend_distance = 1;
    const auto edge = draw(1, 0, 2);
    JAGE_CHECK(std::fabs(edge[0] - red * (128.0f / 255.0f)) < 0.01f);
    JAGE_CHECK(std::fabs(edge[2] - blue * (127.0f / 255.0f)) < 0.01f);
    w.get<rn::AmbientVolume>(carrier)->blend_distance = 0.1f;
    w.get<rn::AmbientVolume>(carrier)->c1 = {0, 1, 0};
    draw(1, 1);
    w.get<rn::AmbientVolume>(carrier)->c1 = {1, 0, 0};
    draw(1, 0);
    draw(3, 2);
    for (const auto mat : {lit, graph, ambient_node}) {
        h.renderer->bind_material(4002, mat);
        x += 8;
        w.get<Transform>(carrier)->position = {x, 0, 0};
        draw(1, 0);
        draw(3, 2);
        JAGE_CHECK(w.add(floor, jage::ecs::type_id<rn::RendererAmbient>()));
        draw(1, -1);
        w.get<rn::RendererAmbient>(floor)->c0 = {0, 1, 0};
        draw(1, 1);
        w.remove(floor, jage::ecs::type_id<rn::RendererAmbient>());
        draw(1, 0);
        settings.low_forms = true;
        draw(1, 0);
        settings.low_forms = false;
    }
    h.renderer->bind_material(4002, lit);
    x = 0;
    w.get<Transform>(carrier)->position = {};
    draw(1, 0);
    w.get<Transform>(carrier)->rotation = rn::quat_from_euler_degrees(0, 0, 90);
    draw(1, 0);
    w.get<rn::AmbientVolume>(carrier)->axes = rn::AmbientAxes::World;
    draw(1, 1);
    w.get<Transform>(carrier)->rotation = {};
    draw(1, 0);
    const auto unchanged = [&] {
        return !baseline.empty() && pixels.size() == baseline.size() && std::memcmp(baseline.data(), pixels.data(), pixels.size() * sizeof(float)) == 0;
    };
    w.get<rn::AmbientVolume>(carrier)->box_offset.x = 6;
    draw(1, 2);
    JAGE_CHECK(unchanged());
    w.get<rn::AmbientVolume>(carrier)->box_offset.x = 0;
    draw(1, 0);
    w.remove(carrier, jage::ecs::type_id<rn::AmbientVolume>());
    draw(1, 2);
    JAGE_CHECK(unchanged());
    JAGE_CHECK(h.dev->gpu_errors() == 0);
}

JAGE_TEST(shadergraphrender, a_lit_card_takes_the_ground_shadow_without_darkening_in_the_open) {
    Harness& device = harness();
    if (!jage::test::require_graphics_device(device.ok, "shadergraph shadow receiver plane")) return;
    FillGraphs scene(device, "grass");
    scene.tilted_card = true;
    G card;
    card.g = sg::new_graph("grass", sg::TargetMaterial::Lit);
    card.g.target.render_face = sg::RenderFace::Both;
    card.g.target.cast_shadows = false;
    card.g.target.alpha_clip = true;
    const std::string up = card.node("Vector3");
    card.set(up, 2, arr({1}));
    card.link(up, 0, card.block("SurfaceDescription.NormalWS"), 0);
    card.set(card.block("SurfaceDescription.BaseColor"), 0, arr({0.7f, 0.7f, 0.7f}));
    std::array<float, 3> dark{}, open{}, reference{}, geometric{};
    const auto sample = [&](std::uint64_t base, float strength, std::array<float, 3>& sunlit) {
        scene.run(device.material(card.g), base, false, false, strength, 0xFFFFFFFFu, 0xFFFFFFFFu, false, dark, sunlit);
    };
    sample(584100, 0.0f, reference);
    sample(584200, 1.0f, geometric);
    std::string error;
    JAGE_CHECK(sg::set_target(card.g, "shadow_receiver_plane", json::Value("shading_normal"), error));
    sample(584300, 1.0f, open);
    std::printf("    grass: unshadowed %.4f, geometric %.4f, shading %.4f, under slab %.4f\n",
                static_cast<double>(reference[0]), static_cast<double>(geometric[0]), static_cast<double>(open[0]), static_cast<double>(dark[0]));
    JAGE_CHECK(reference[0] > 0.2f && geometric[0] < reference[0] * 0.95f);
    JAGE_CHECK(std::fabs(open[0] - reference[0]) < 0.01f * reference[0] && dark[0] < 0.01f * reference[0]);
}

// The light sg_light_translucency adds takes the shadow of the surface it is on, not one of its own against the normal the graph passes in.
JAGE_TEST(shadergraphrender, light_through_a_card_and_its_surface_share_one_shadow) {
    Harness& device = harness();
    if (!jage::test::require_graphics_device(device.ok, "shadergraph shared leaf shadow")) return;
    FillGraphs scene(device, "shared");
    scene.tilted_card = true;
    float share[2]{};
    for (const bool through : {false, true}) {
        G card;
        card.g = sg::new_graph("shared", sg::TargetMaterial::Lit);
        card.g.target.render_face = sg::RenderFace::Both;
        card.g.target.cast_shadows = false;
        const std::string up = card.node("Vector3");
        card.set(up, 2, arr({1}));
        card.link(up, 0, card.block("SurfaceDescription.NormalWS"), 0);
        const float base = through ? 0.0f : 0.7f;
        card.set(card.block("SurfaceDescription.BaseColor"), 0, arr({base, base, base}));
        if (through) {
            json::Object s;
            s.emplace_back("function", json::Value("SharedShadow"));
            s.emplace_back("source_type", json::Value("string"));
            // distortion -3 and power 1: the sun above a normal that points up passes in full
            s.emplace_back("body", json::Value("Out = sg_light_translucency(PositionWS, NormalWS, -3.0, 1.0, 1.0, 0.0, 1.0);"));
            const auto port = [](std::int64_t id, const char* name) { json::Object o; o.emplace_back("id", json::Value(id)); o.emplace_back("name", json::Value(name)); o.emplace_back("type", json::Value("vector3")); return json::Value(std::move(o)); };
            json::Array ins, outs;
            ins.emplace_back(port(0, "PositionWS")); ins.emplace_back(port(1, "NormalWS")); outs.emplace_back(port(2, "Out"));
            s.emplace_back("inputs", json::Value(std::move(ins)));
            s.emplace_back("outputs", json::Value(std::move(outs)));
            const std::string position = card.node("Position", setting("space", json::Value("world")));
            const std::string cf = card.node("CustomFunction", json::Value(std::move(s)));
            card.link(position, 0, cf, 0);
            card.link(up, 0, cf, 1);
            card.link(cf, 2, card.block("SurfaceDescription.Emission"), 0);
        }
        std::array<float, 3> dark{}, open{}, shadowed{};
        const std::uint64_t id = through ? 586200 : 586000;
        scene.run(device.material(card.g), id, false, false, 0.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, dark, open);
        scene.run(device.material(card.g), id + 100, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, dark, shadowed);
        JAGE_CHECK(open[0] > 0.1f);
        share[through ? 1 : 0] = shadowed[0] / open[0];
    }
    std::printf("    shadow of the card: surface %.4f, light through it %.4f\n", static_cast<double>(share[0]), static_cast<double>(share[1]));
    JAGE_CHECK(share[0] < 0.95f && std::fabs(share[1] - share[0]) < 0.02f);
}

// A leaf seen from below under the sun, in the reduced lighting too, then under a lamp: dark without the term, lit through with it, nothing under the slab's shadow, nothing past its distance.
JAGE_TEST(shadergraphrender, a_leaf_lit_from_behind_is_brighter_and_takes_the_shadow) {
    Harness& device = harness();
    if (!jage::test::require_graphics_device(device.ok, "shadergraph leaf translucency")) return;
    FillGraphs scene(device, "leaf");
    G card;
    card.g = sg::new_graph("leaf", sg::TargetMaterial::Lit);
    card.g.target.render_face = sg::RenderFace::Both;
    const std::string down = card.node("Vector3");
    card.set(down, 2, arr({-1}));
    card.link(down, 0, card.block("SurfaceDescription.NormalWS"), 0);
    card.set(card.block("SurfaceDescription.BaseColor"), 0, arr({0.7f, 0.7f, 0.7f}));
    std::array<float, 3> shadowed{}, plain{}, through{}, near_only{};
    std::string error;
    const std::uint32_t opaque = device.material(card.g);
    scene.run(opaque, 585100, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, shadowed, plain);
    JAGE_CHECK(sg::set_target(card.g, "subsurface", json::Value("leaf"), error));
    const std::uint32_t leaf = device.material(card.g);
    scene.run(leaf, 585200, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, shadowed, through);
    std::array<float, 3> low_dark{}, low_through{};
    scene.low_forms = true;
    scene.run(leaf, 585600, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, low_dark, low_through);
    scene.low_forms = false;
    std::printf("    leaf from behind in the reduced lighting: %.4f, under slab %.4f\n", static_cast<double>(low_through[0]), static_cast<double>(low_dark[0]));
    JAGE_CHECK(low_through[0] > plain[0] + 0.1f && low_dark[0] < 0.01f * low_through[0]);
    std::array<float, 3> lamp_dark{}, lamp_plain{}, lamp_through{};
    scene.lamp = true;
    scene.run(opaque, 585400, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, lamp_dark, lamp_plain);
    scene.run(leaf, 585500, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, lamp_dark, lamp_through);
    scene.lamp = false;
    std::printf("    leaf from behind under a lamp: plain %.4f, leaf %.4f, under slab %.4f\n", static_cast<double>(lamp_plain[0]), static_cast<double>(lamp_through[0]), static_cast<double>(lamp_dark[0]));
    JAGE_CHECK(lamp_through[0] > lamp_plain[0] + 0.1f && lamp_dark[0] < 0.01f * lamp_through[0]);
    std::array<float, 3> other{};
    JAGE_CHECK(sg::set_target(card.g, "translucency_distance", json::Value(6.0), error));  // the card is 12 m away
    scene.run(device.material(card.g), 585300, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, other, near_only);
    std::printf("    leaf from behind: plain %.4f, leaf %.4f, under slab %.4f, past its distance %.4f\n",
                static_cast<double>(plain[0]), static_cast<double>(through[0]), static_cast<double>(shadowed[0]), static_cast<double>(near_only[0]));
    JAGE_CHECK(through[0] > plain[0] + 0.1f && shadowed[0] < 0.01f * through[0]);
    JAGE_CHECK(std::fabs(near_only[0] - plain[0]) < 0.001f);
}

JAGE_TEST(shadergraphrender, directional_fill_reuses_main_light_shadow_on_lit_and_custom_graphs) {
    Harness& h = harness();
    if (!h.ok) return;
    FillGraphs f(h, "main");
    const std::uint32_t lit_mat = f.lit();
    const std::uint32_t custom6_mat = f.custom(
        "FillSample6",
        "float3 mc; float ms; (void)sg_main_light(PositionWS, NormalWS, mc, ms);"
        "uint n = sg_additional_directional_light_count(PositionWS);"
        "float3 fc = float3(0, 0, 0); float fs = 1.0;"
        "if (n > 0u) (void)sg_additional_directional_light(0u, PositionWS, NormalWS, ms, fc, fs);"
        "float3 oob_c; float oob_s; (void)sg_additional_directional_light(1u, PositionWS, NormalWS, ms, oob_c, oob_s);"
        "Out = float3(mc.r * ms, fc.g * fs, (n == 1u && oob_c.r == 0.0 && oob_s > 0.99) ? 10.0 : 0.0);");
    const std::uint32_t custom5_mat = f.custom(
        "FillSample5",
        "float3 fc; float fs; (void)sg_additional_directional_light(0u, PositionWS, NormalWS, fc, fs);"
        "Out = fc * fs;");
    const std::uint32_t trans_mat = f.custom(
        "FillTranslucency",
        "Out = sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 1.0, 0.0, 1.0);");

    std::array<float, 3> sh_v{}, lit_v{};
    auto report = [&](const char* what, bool ok) {
        if (!ok) std::printf("    %s: under the slab (%.4f, %.4f), beside it (%.4f, %.4f)\n", what, static_cast<double>(sh_v[0]), static_cast<double>(sh_v[1]), static_cast<double>(lit_v[0]), static_cast<double>(lit_v[1]));
        JAGE_CHECK(ok);
    };
    // (a) Lit ShaderGraph (sg_forward_lit): control, enabled (1.0), and partial (0.5).
    f.run(lit_mat, 583100, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[0] > 0.2f && lit_v[1] > 0.1f && sh_v[0] < 0.01f && std::fabs(sh_v[1] - lit_v[1]) < 1e-3f);
    f.run(lit_mat, 583100, true, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(sh_v[1] < 0.01f * lit_v[1]);
    f.run(lit_mat, 583100, true, false, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(std::fabs(sh_v[0] / lit_v[0] - 0.5f) < 0.02f && std::fabs(sh_v[1] / lit_v[1] - sh_v[0] / lit_v[0]) < 0.01f);

    // (b) CustomFunction 6-arg sg_additional_directional_light + count + out-of-range slot + layer-masked sun.
    f.run(custom6_mat, 583200, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[1] > 0.5f && std::fabs(sh_v[1] - lit_v[1]) < 1e-3f && lit_v[2] > 0.005f);
    f.run(custom6_mat, 583200, true, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[1] > 0.5f && sh_v[1] < 0.01f * lit_v[1] && lit_v[2] > 0.005f);
    f.run(custom6_mat, 583200, true, false, 1.0f, 0x2u, 0x1u, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[0] < 1e-4f && lit_v[1] > 0.5f && sh_v[1] < 0.01f * lit_v[1]);

    // (c) CustomFunction 5-arg sg_additional_directional_light.
    f.run(custom5_mat, 583300, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[1] > 0.5f && std::fabs(sh_v[1] - lit_v[1]) < 1e-3f);
    f.run(custom5_mat, 583300, true, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, sh_v, lit_v);
    JAGE_CHECK(lit_v[1] > 0.5f && sh_v[1] < 0.01f * lit_v[1]);

    // (d) sg_light_translucency: non-main directional with use_main_light_shadow=false stays unshadowed; true is shadowed.
    f.run(trans_mat, 583400, false, true, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, sh_v, lit_v);
    report("translucency, option off", lit_v[1] > 0.1f && std::fabs(sh_v[1] - lit_v[1]) < 0.02f * lit_v[1]);
    f.run(trans_mat, 583400, true, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, true, sh_v, lit_v);
    report("translucency, option on", lit_v[1] > 0.1f && sh_v[1] < 0.01f * lit_v[1]);
}

// A fill that casts through cascades of its own is shadowed by them in a custom graph where the Lit graph shadows it.
JAGE_TEST(shadergraphrender, a_custom_graph_reads_the_own_cascades_of_an_additional_directional_light) {
    Harness& h = harness();
    if (!h.ok) return;
    FillGraphs f(h, "own");
    const std::uint32_t lit_mat = f.lit();
    const std::uint32_t five = f.custom(
        "FillOwn5",
        "float3 fc; float fs; (void)sg_additional_directional_light(0u, PositionWS, NormalWS, fc, fs);"
        "Out = fc * fs;");
    const std::uint32_t six = f.custom(
        "FillOwn6",
        "float3 mc; float ms; (void)sg_main_light(PositionWS, NormalWS, mc, ms);"
        "float3 fc; float fs; (void)sg_additional_directional_light(0u, PositionWS, NormalWS, ms, fc, fs);"
        "Out = fc * fs;");
    std::array<float, 3> a{}, b{};
    std::vector<float> lit_frame, five_frame, six_frame, flat_frame;
    f.run(lit_mat, 583500, false, true, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, a, b, &lit_frame);
    f.run(five, 583600, false, true, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, a, b, &five_frame);
    f.run(six, 583700, false, true, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, a, b, &six_frame);
    f.run(five, 583600, false, false, 1.0f, 0xFFFFFFFFu, 0xFFFFFFFFu, false, a, b, &flat_frame);
    const std::size_t pixels = 64u * 64u * 4u;
    JAGE_CHECK(lit_frame.size() == pixels && five_frame.size() == pixels && six_frame.size() == pixels && flat_frame.size() == pixels);
    if (lit_frame.size() != pixels || five_frame.size() != pixels || six_frame.size() != pixels || flat_frame.size() != pixels) return;
    // the plane's inner pixels: the fill's green of each frame against the frame's brightest
    auto green = [](const std::vector<float>& frame, std::uint32_t x, std::uint32_t y) { return frame[(static_cast<std::size_t>(y) * 64u + x) * 4u + 1u]; };
    float top[4] = {0, 0, 0, 0};
    const std::vector<float>* frames[4] = {&lit_frame, &five_frame, &six_frame, &flat_frame};
    for (std::uint32_t y = 12; y < 52; ++y) for (std::uint32_t x = 12; x < 52; ++x) for (int k = 0; k < 4; ++k) top[k] = std::max(top[k], green(*frames[k], x, y));
    JAGE_CHECK(top[0] > 0.05f && top[1] > 0.5f && top[2] > 0.5f && top[3] > 0.5f);
    std::size_t dark = 0, open = 0, wrong = 0, flat_dark = 0;
    for (std::uint32_t y = 12; y < 52; ++y)
        for (std::uint32_t x = 12; x < 52; ++x) {
            const float lit = green(lit_frame, x, y) / top[0], c5 = green(five_frame, x, y) / top[1], c6 = green(six_frame, x, y) / top[2];
            if (green(flat_frame, x, y) < 0.98f * top[3]) ++flat_dark;
            if (lit < 0.01f) { ++dark; if (c5 > 0.05f || c6 > 0.05f) ++wrong; }
            else if (lit > 0.9f) { ++open; if (c5 < 0.85f || c6 < 0.85f) ++wrong; }
        }
    const bool ok = dark >= 16 && open >= 16 && wrong == 0 && flat_dark == 0;
    if (!ok) std::printf("    %zu pixels in the fill's own shadow, %zu open, %zu where a custom graph differs from the Lit graph, %zu dark without the fill's cascades\n", dark, open, wrong, flat_dark);
    JAGE_CHECK(ok);
}

// Opaque graph stages without discard must produce identical screen-space derivatives on indexed and unindexed meshes.
JAGE_TEST(shadergraphrender, opaque_graph_derivatives_match_between_indexed_and_unindexed_meshes) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    constexpr int kTris = 12;
    std::vector<rn::GpuVertex> idx_v(kTris + 1);
    const auto make_v = [](float x, float y, float z) {
        rn::GpuVertex v{};
        v.px = x; v.py = y; v.pz = z;
        v.nz = 1.0f; v.tx = 1.0f; v.tw = 1.0f;
        v.u0 = x * 0.25f + 0.5f; v.v0 = y * 0.25f + 0.5f;
        v.color = 0xFFFFFFFFu;
        return v;
    };
    idx_v[0] = make_v(0.0f, 0.0f, 1.4f);
    for (int i = 0; i < kTris; ++i) {
        const float a = static_cast<float>(i) * (2.0f * kPi / static_cast<float>(kTris));
        idx_v[static_cast<std::size_t>(i + 1)] = make_v(3.2f * std::cos(a), 3.2f * std::sin(a), 0.0f);
    }
    std::vector<std::uint32_t> idx_i, unidx_i;
    std::vector<rn::GpuVertex> unidx_v;
    for (int i = 0; i < kTris; ++i) {
        const std::uint32_t a = 0u;
        const std::uint32_t b = static_cast<std::uint32_t>(i + 1);
        const std::uint32_t c = static_cast<std::uint32_t>((i + 1) % kTris + 1);
        idx_i.push_back(a); idx_i.push_back(b); idx_i.push_back(c);
        const std::uint32_t base = static_cast<std::uint32_t>(unidx_v.size());
        unidx_v.push_back(idx_v[a]); unidx_v.push_back(idx_v[b]); unidx_v.push_back(idx_v[c]);
        unidx_i.push_back(base); unidx_i.push_back(base + 1u); unidx_i.push_back(base + 2u);
    }
    const std::uint32_t m_idx = h.renderer->meshes().add_vertices("sgr/fan-indexed", idx_v, idx_i);
    const std::uint32_t m_unidx = h.renderer->meshes().add_vertices("sgr/fan-unindexed", unidx_v, unidx_i);
    JAGE_CHECK(m_idx != 0 && m_unidx != 0);

    G g;
    const std::string pos = g.node("Position", setting("space", json::Value("world")));
    const std::string ddxy = g.node("DDXY");
    g.link(pos, 0, ddxy, 0);
    g.out(ddxy, 1);
    const std::uint32_t mat = h.material(g.g);

    std::vector<float> img_idx, img_unidx;
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 1}, mat, m_idx}}, img_idx));
    JAGE_CHECK(h.render({{{{0, 0, 0}, 0, 1}, mat, m_unidx}}, img_unidx));
    JAGE_CHECK(img_idx.size() == static_cast<std::size_t>(kSize) * kSize * 4u && img_unidx.size() == img_idx.size());
    std::size_t nonzero = 0, differ = 0;
    float max_diff = 0.0f;
    for (std::size_t p = 0; p < img_idx.size(); p += 4u) {
        const float mag = img_unidx[p] + img_unidx[p + 1u] + img_unidx[p + 2u];
        if (mag > 0.05f) ++nonzero;
        float d = 0.0f;
        for (std::size_t c = 0; c < 3u; ++c) d = std::max(d, std::fabs(img_idx[p + c] - img_unidx[p + c]));
        if (d > max_diff) max_diff = d;
        if (d > 1e-4f) ++differ;
    }
    std::printf("    indexed vs unindexed fan: %zu non-zero pixels, %zu differing (> 1e-4), max diff %g\n", nonzero, differ, static_cast<double>(max_diff));
    JAGE_CHECK(nonzero > 100 && differ == 0);
    JAGE_CHECK(!rn::RenderSettings{}.metal_quad_guard && rn::test_scene_settings().metal_quad_guard);
    rn::RenderSettings rs_on;
    rs_on.metal_quad_guard = true;
    rn::RenderSettings rs_back;
    std::vector<std::string> rs_issues;
    rn::render_settings_from_json(rn::render_settings_to_json(rs_on), rs_back, rs_issues);
    JAGE_CHECK(rs_issues.empty() && rs_back.metal_quad_guard);
}

JAGE_TEST(shadergraphrender, sample_texture_3d_reads_bound_volume_and_white_default) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    // 2x2x4 linear RGBA8 volume: one distinct colour per Z slice
    const std::uint8_t slice_colors[4][4] = {
        {255, 0, 0, 255},
        {0, 255, 0, 255},
        {0, 0, 255, 255},
        {255, 255, 0, 255},
    };
    std::vector<std::uint8_t> voxels;
    voxels.reserve(2u * 2u * 4u * 4u);
    for (int z = 0; z < 4; ++z)
        for (int i = 0; i < 4; ++i)
            voxels.insert(voxels.end(), std::begin(slice_colors[z]), std::end(slice_colors[z]));
    const std::uint32_t vol = h.renderer->textures().add_volume("sgr/volume-3d", 2, 2, 4, voxels, false);
    JAGE_CHECK(vol != 0);

    auto make_graph = [](const char* mip_mode, bool vertex_lod, bool point = false) {
        G g;
        std::string prop_vol, prop_uvw, error;
        JAGE_CHECK(sg::add_property(g.g, "texture3d", "Volume", "_Volume", prop_vol, error));
        JAGE_CHECK(sg::add_property(g.g, "vector3", "UVW", "_UVW", prop_uvw, error));
        const std::string pv = g.node("Property", setting("property", json::Value(prop_vol)));
        const std::string pu = g.node("Property", setting("property", json::Value(prop_uvw)));
        const std::string samp = g.node("SampleTexture3D", setting("mip_mode", json::Value(mip_mode)));
        g.link(pv, 0, samp, 1);
        g.link(pu, 0, samp, 2);
        if (point) g.link(g.node("SamplerState", setting("filter", json::Value("point"))), 0, samp, 3);
        if (vertex_lod) {
            std::string vblk;
            JAGE_CHECK(sg::add_block(g.g, "VertexDescription.Vol#4", vblk, error));
            g.link(samp, 0, vblk, 0);
            json::Object cs; cs.emplace_back("block", json::Value("Vol")); cs.emplace_back("width", json::Value(4));
            const std::string ci = g.node("CustomInterpolator", json::Value(std::move(cs)));
            g.out(ci, 0);
        } else {
            g.out(samp, 0);
        }
        return g.g;
    };

    const Placement place{{0, 0, 0}, 0, 4};
    std::vector<float> img;
    json::Object bound_tex;
    bound_tex.emplace_back("_Volume", json::Value("sgr/volume-3d"));
    const json::Value bound(std::move(bound_tex));

    struct Case { const char* name; const char* mode; bool vertex_lod; float z; std::vector<float> want; };
    const Case cases[] = {
        {"std z0 red", "standard", false, 0.125f, {1.0f, 0.0f, 0.0f}},
        {"std z1 green", "standard", false, 0.375f, {0.0f, 1.0f, 0.0f}},
        {"std z2 blue", "standard", false, 0.625f, {0.0f, 0.0f, 1.0f}},
        {"std z3 yellow", "standard", false, 0.875f, {1.0f, 1.0f, 0.0f}},
        {"std z01 blend", "standard", false, 0.25f, {0.5f, 0.5f, 0.0f}},
        {"frag lod z2 blue", "lod", false, 0.625f, {0.0f, 0.0f, 1.0f}},
        {"vert lod z3 yellow", "lod", true, 0.875f, {1.0f, 1.0f, 0.0f}},
    };
    for (const Case& c : cases) {
        json::Object props;
        props.emplace_back("_UVW", arr({0.5f, 0.5f, c.z}));
        const std::uint32_t mat = h.material(make_graph(c.mode, c.vertex_lod), json::Value(std::move(props)), bound);
        JAGE_CHECK(h.render({{place, mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), c.want, 0.02f, c.name));
    }

    {
        const auto errors = jage::core::diagnostic_counts().error;
        const std::uint32_t volume = h.material(make_graph("standard", false, true), setting("_UVW", arr({0.5f, 0.5f, 0.375f})), bound);
        JAGE_CHECK(h.render({{place, volume}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0, 1, 0}, 0.02f, "one volume unit with a point sampler"));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
    }
    {
        G g;
        std::string prop, error;
        JAGE_CHECK(sg::add_property(g.g, "texture3d", "Volume", "_Volume", prop, error));
        const auto volume = g.node("SampleTexture3D"), flat = g.node("SampleTexture2D"), product = g.node("Multiply");
        g.link(g.node("Property", setting("property", json::Value(prop))), 0, volume, 1);
        g.set(volume, 2, arr({0.5f, 0.5f, 0.375f}));
        g.link(g.node("SamplerState", setting("filter", json::Value("point"))), 0, flat, 3);
        g.link(volume, 0, product, 0); g.link(flat, 0, product, 1); g.out(product, 2);
        const auto warnings = jage::core::diagnostic_counts().warning;
        const auto mixed = h.material(g.g, json::Value(json::Object{}), bound);
        JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings);
        JAGE_CHECK(h.render({{place, mixed}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0, 1, 0}, 0.02f, "2D sampler leaves the volume alone"));
    }
    // unbound Texture3D property binds the 1x1x1 white volume default (never a 2D handle)
    {
        json::Object props;
        props.emplace_back("_UVW", arr({0.5f, 0.5f, 0.5f}));
        const std::uint32_t mat = h.material(make_graph("standard", false), json::Value(std::move(props)));
        JAGE_CHECK(h.render({{place, mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {1.0f, 1.0f, 1.0f}, 0.02f, "unbound 3D white default"));
    }
}

JAGE_TEST(shadergraphrender, texture_3d_fallbacks_survive_streamed_release_refuse_wrong_types_and_load_texture_files) {
    Harness& h = harness();
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    rn::Renderer& rn_dev = *h.renderer;
    const Placement place{{0, 0, 0}, 0, 4};
    std::vector<float> img;

    auto make_vol_graph = []() {
        G g;
        std::string prop_vol, prop_uvw, error;
        JAGE_CHECK(sg::add_property(g.g, "texture3d", "Volume", "_Volume", prop_vol, error));
        JAGE_CHECK(sg::add_property(g.g, "vector3", "UVW", "_UVW", prop_uvw, error));
        const std::string pv = g.node("Property", setting("property", json::Value(prop_vol)));
        const std::string pu = g.node("Property", setting("property", json::Value(prop_uvw)));
        const std::string samp = g.node("SampleTexture3D", setting("mip_mode", json::Value("standard")));
        g.link(pv, 0, samp, 1);
        g.link(pu, 0, samp, 2);
        g.out(samp, 0);
        return g.g;
    };

    // M1: unset Texture3D/Array/Cube fallbacks are Global residency and never owned by a streamed asset that first touched them.
    {
        const std::uint32_t fb_vol = rn_dev.textures().fallback_white_volume();
        const std::uint32_t fb_arr = rn_dev.textures().fallback_white_array();
        const std::uint32_t fb_cube = rn_dev.textures().fallback_white_cube();
        const std::uint32_t global_cap = h.dev->capabilities().bindless_global;
        JAGE_CHECK(fb_vol != 0 && fb_arr != 0 && fb_cube != 0);
        JAGE_CHECK(fb_vol < global_cap && fb_arr < global_cap && fb_cube < global_cap);

        sg::Graph g = make_vol_graph();
        const std::string ref = "sgr/streamed-unset-3d";
        json::Value m = sg::default_material(g, ref, ref);
        m.find("properties")->set("_UVW", arr({0.5f, 0.5f, 0.5f}));
        rn::TextureStore::TouchLog touched;
        std::vector<std::string> issues;
        rn_dev.textures().set_touch_log(&touched);
        const std::uint32_t streamed_mat = rn::add_graph_material(rn_dev.materials(), rn_dev.textures(), ref, g, ref, m, {}, sg::GenerateOptions{}, issues);
        rn_dev.textures().set_touch_log(nullptr);
        JAGE_CHECK(streamed_mat != 0xFFFFFFFFu && issues.empty());
        const auto has_key = [](const std::vector<std::string>& v, std::string_view k) { return std::find(v.begin(), v.end(), k) != v.end(); };
        JAGE_CHECK(!has_key(touched.added, "$jage-fallback-white-volume") && !has_key(touched.read, "$jage-fallback-white-volume"));

        constexpr std::uint64_t kStreamedId = 0x51F029350001ull;
        rn_dev.own_asset_textures(kStreamedId, touched, rn::Renderer::AssetOwner::Streamed);
        rn_dev.own_asset(kStreamedId, rn::Renderer::AssetOwner::Streamed, {ref});
        rn_dev.bind_material(kStreamedId, streamed_mat);

        // Runtime graph material (no touch log) with unset Texture3D property shares the global white volume fallback.
        const std::uint32_t runtime_mat = h.material(make_vol_graph(), setting("_UVW", arr({0.5f, 0.5f, 0.5f})));
        const std::uint64_t release_ids[] = {kStreamedId};
        (void)rn_dev.release_streamed_assets(release_ids);
        JAGE_CHECK(rn_dev.textures().find("$jage-fallback-white-volume") == fb_vol);
        JAGE_CHECK(h.render({{place, runtime_mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {1.0f, 1.0f, 1.0f}, 0.02f, "M1 runtime white after streamed release"));
    }

    // binding a 2D texture key into a Texture3D slot is refused with a warning and falls back to the white volume (material and PropertyBlock).
    {
        const std::uint8_t blue2d[4] = {0, 0, 255, 255};
        const std::uint32_t tex2d = rn_dev.textures().add_rgba8("sgr/plain-2d-for-mismatch", 1, 1, blue2d, false);
        JAGE_CHECK(tex2d != 0);

        sg::Graph g = make_vol_graph();
        const std::string ref = "sgr/mismatch-3d";
        json::Value m = sg::default_material(g, ref, ref);
        m.find("properties")->set("_UVW", arr({0.5f, 0.5f, 0.5f}));
        m.set("textures", setting("_Volume", json::Value("sgr/plain-2d-for-mismatch")));
        std::vector<std::string> issues;
        rn::GraphMaterialLayout layout;
        const std::uint32_t mat = rn::add_graph_material(rn_dev.materials(), rn_dev.textures(), ref, g, ref, m, {}, sg::GenerateOptions{}, issues, {}, &layout);
        bool warned = false;
        for (const std::string& i : issues) if (i.find("is a 2D texture, the 3D default reads") != std::string::npos) warned = true;
        JAGE_CHECK(warned);
        JAGE_CHECK(h.render({{place, mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {1.0f, 1.0f, 1.0f}, 0.02f, "2D key in 3D slot falls back to white"));

        rn::PropertyBlock pb;
        pb.set_texture("_Volume", "sgr/plain-2d-for-mismatch");
        std::vector<std::uint32_t> words(16, 0u);
        words[0] = rn_dev.textures().fallback_white_volume();
        std::vector<std::string> unknown;
        pb.apply_graph(words, layout, rn_dev.textures(), unknown);
        bool pb_warned = false;
        for (const std::string& u : unknown) if (u.find("is a 2D texture, expected 3D") != std::string::npos) pb_warned = true;
        JAGE_CHECK(pb_warned && words[0] == rn_dev.textures().fallback_white_volume());
    }

    // loading a Texture3D .texture file through load_graph_material, and late TextureStore registration via refresh_texture.
    {
        const jage::test::TempDir tmp("sg-volume-file");
        const std::string graph_rel = "vol.shadergraph.json";
        const std::string tex_rel = "fx/vol.texture";
        JAGE_CHECK(jage::platform::create_directories(tmp.child("fx")));
        sg::Graph g = make_vol_graph();
        JAGE_CHECK(jage::platform::write_text(tmp.child(graph_rel), json::write(g.to_json())));

        jage::assets::TextureFile tf;
        tf.kind = jage::assets::TextureFile::Kind::Texture3D;
        tf.width = 2; tf.height = 2; tf.depth = 2;
        tf.srgb = false;
        tf.rgba8.resize(2u * 2u * 2u * 4u);
        for (std::size_t i = 0; i < 4; ++i) {
            tf.rgba8[i * 4 + 0] = 255; tf.rgba8[i * 4 + 1] = 0; tf.rgba8[i * 4 + 2] = 0; tf.rgba8[i * 4 + 3] = 255;
            tf.rgba8[(4 + i) * 4 + 0] = 0; tf.rgba8[(4 + i) * 4 + 1] = 0; tf.rgba8[(4 + i) * 4 + 2] = 255; tf.rgba8[(4 + i) * 4 + 3] = 255;
        }
        std::vector<std::uint8_t> bytes;
        std::string serr;
        JAGE_CHECK(jage::assets::serialize_texture_file(tf, bytes, serr));
        JAGE_CHECK(jage::platform::write_file(tmp.child(tex_rel), bytes));

        json::Value m = sg::default_material(g, graph_rel, graph_rel);
        m.find("properties")->set("_UVW", arr({0.5f, 0.5f, 0.75f}));
        m.set("textures", setting("_Volume", json::Value(tex_rel)));
        std::vector<std::string> issues;
        const std::uint32_t file_mat = rn::load_graph_material(rn_dev.materials(), rn_dev.textures(), "sgr/vol-file-mat", m, tmp.path(), {}, issues);
        for (const std::string& i : issues) std::printf("    load .texture issue: %s\n", i.c_str());
        JAGE_CHECK(issues.empty());
        JAGE_CHECK(h.render({{place, file_mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.0f, 0.0f, 1.0f}, 0.02f, ".texture file z=1 blue"));

        // Late registration: material references sgr/late-vol before upload (reads white), then add_volume + refresh_texture updates it to green.
        const std::string late_ref = "sgr/late-vol";
        json::Value m_late = sg::default_material(g, "sgr/late-g", "sgr/late-g");
        m_late.find("properties")->set("_UVW", arr({0.5f, 0.5f, 0.5f}));
        m_late.set("textures", setting("_Volume", json::Value(late_ref)));
        issues.clear();
        const std::uint32_t late_mat = rn::add_graph_material(rn_dev.materials(), rn_dev.textures(), "sgr/late-mat", g, "sgr/late-g", m_late, {}, sg::GenerateOptions{}, issues);
        JAGE_CHECK(!issues.empty());
        JAGE_CHECK(h.render({{place, late_mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {1.0f, 1.0f, 1.0f}, 0.02f, "late volume before registration reads white"));

        const std::uint8_t green_vol[4] = {0, 255, 0, 255};
        JAGE_CHECK(rn_dev.textures().add_volume(late_ref, 1, 1, 1, green_vol, false) != 0);
        rn_dev.materials().refresh_texture(late_ref, rn_dev.textures());
        JAGE_CHECK(h.render({{place, late_mat}}, img));
        JAGE_CHECK(close(Harness::at(img, 16, 16), {0.0f, 1.0f, 0.0f}, 0.02f, "late volume after refresh_texture reads green"));
    }
}

JAGE_TEST(shadergraphrender, an_edited_graph_retires_its_old_program_and_the_counts_stay_level) {
    namespace p = jage::platform;
    Harness h;
    if (!jage::test::require_graphics_device(h.ok, "shadergraph rendering")) return;
    std::vector<float> img;
    std::set<std::string> shaders;
    // one material key whose graph is edited: each constant is a new generated source under a new shader name
    const auto edit = [&](float value) {
        G g;
        const auto color = g.node("Vector3");
        g.set(color, 1, arr({value}));
        g.out(color, 0);
        json::Value m = sg::default_material(g.g, "sgr/edited", "sgr/edited");
        m.set("textures", json::Value(json::Object{}));
        const rn::MaterialTextureLoader none;
        std::vector<std::string> issues;
        const std::uint32_t index = rn::add_graph_material(h.renderer->materials(), h.renderer->textures(), "sgr/edited", g.g, "sgr/edited", m, none, sg::GenerateOptions{}, issues);
        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        JAGE_CHECK(issues.empty());
        shaders.insert(std::string(h.renderer->materials().shader_of(index)));
        return index;
    };
    const auto drawn = [&](float value) { return std::abs(Harness::at(img, 16, 16)[0] - value) < 0.002f; };
    constexpr int kEdits = 12, kWorkerEdits = 6;
    rn::Renderer::GraphProgramCounts level;
    for (int i = 0; i < kEdits; ++i) {
        const float value = 0.2f + 0.03f * static_cast<float>(i);
        const std::uint32_t m = edit(value);
        JAGE_CHECK(h.render({{{}, m}}, img));
        JAGE_CHECK(drawn(value));
        const rn::Renderer::GraphProgramCounts c = h.renderer->graph_program_counts();
        std::printf("    edit %d: %zu programs, %zu pipelines, %zu cached stages, %llu retired\n", i, c.programs, c.pipelines, c.cached_stages, static_cast<unsigned long long>(c.retired));
        // the third frame is the level: the first two may still add the forms a frame with a history asks for
        if (i == 2) level = c;
        JAGE_CHECK(c.programs == 1 && c.waiting == 0 && c.retired == static_cast<std::uint64_t>(i));
        if (i > 2) JAGE_CHECK(c.pipelines == level.pipelines && c.cached_stages == level.cached_stages);
    }
    JAGE_CHECK(shaders.size() == static_cast<std::size_t>(kEdits));
    JAGE_CHECK(level.pipelines > 0);
    // with the worker: every second edit is left after one frame, so its stages or pipelines may be in the making when it is retired
    h.renderer->set_threaded_pipelines(true, 0, 2'000'000);
    float value = 0;
    std::uint32_t m = 0;
    for (int i = 0; i < kWorkerEdits; ++i) {
        value = 0.6f + 0.03f * static_cast<float>(i);
        m = edit(value);
        JAGE_CHECK(h.render({{{}, m}}, img));
        if ((i & 1) != 0) continue;
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && !drawn(value);) {
            p::sleep_ns(2'000'000);
            JAGE_CHECK(h.render({{{}, m}}, img));
        }
        JAGE_CHECK(drawn(value));
    }
    rn::Renderer::GraphProgramCounts last = h.renderer->graph_program_counts();
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (!drawn(value) || last.waiting != 0);) {
        p::sleep_ns(2'000'000);
        JAGE_CHECK(h.render({{{}, m}}, img));
        last = h.renderer->graph_program_counts();
    }
    std::printf("    with the worker: %zu programs, %zu pipelines, %zu cached stages, %zu waiting, %llu retired\n", last.programs, last.pipelines, last.cached_stages, last.waiting, static_cast<unsigned long long>(last.retired));
    JAGE_CHECK(drawn(value));
    JAGE_CHECK(last.programs == 1 && last.waiting == 0 && last.pipelines <= level.pipelines && last.cached_stages <= level.cached_stages);
    JAGE_CHECK(last.retired == static_cast<std::uint64_t>(kEdits + kWorkerEdits - 1));
    JAGE_CHECK(shaders.size() == static_cast<std::size_t>(kEdits + kWorkerEdits));
}

// Absolute World planar ground pattern stays invariant across a Flat SceneOrigin shift (manual 18).
JAGE_TEST(shadergraphrender, absolute_world_planar_ground_stays_invariant_across_a_flat_origin_shift) {
    Harness h;
    if (!h.ok) return;
    G g;
    const std::string pos = g.node("Position", setting("space", json::Value("absolute_world")));
    const std::string frac = g.node("Fraction");
    g.link(pos, 0, frac, 0);
    g.out(frac, 1);
    const std::uint32_t mat = h.material(g.g);
    const jage::ecs::Entity origin_e = h.world.create<jage::scene::SceneOrigin>();
    jage::scene::SceneOrigin* origin = h.world.get<jage::scene::SceneOrigin>(origin_e);
    origin->space = jage::scene::WorldSpace::Flat;
    origin->ecef = {0.0, 0.0, 0.0};
    const Placement place{{0.0f, 0.0f, 0.0f}, 0.0f, 4.0f};
    std::vector<float> before, after;
    h.shift = {0.0f, 0.0f, 0.0f};
    JAGE_CHECK(h.render({{place, mat}}, before));
    const double sx = 517.5, sy = 15.5, sz = -313.5;
    origin->ecef = {sx, sy, sz};
    h.shift = {-static_cast<float>(sx), -static_cast<float>(sy), -static_cast<float>(sz)};
    JAGE_CHECK(h.render({{place, mat}}, after));
    double sum = 0.0, worst = 0.0;
    for (std::size_t i = 0; i < before.size(); i += 4) {
        for (int c = 0; c < 3; ++c) {
            const double d = std::fabs(static_cast<double>(before[i + static_cast<std::size_t>(c)]) - static_cast<double>(after[i + static_cast<std::size_t>(c)]));
            sum += d;
            worst = std::max(worst, d);
        }
    }
    const double mean = sum / static_cast<double>(before.size() / 4 * 3);
    std::printf("    planar ground flat shift (517.5, 15.5, -313.5): mean=%.6f worst=%.6f\n", mean, worst);
    JAGE_CHECK(mean < 0.005 && worst < 0.02);
}
