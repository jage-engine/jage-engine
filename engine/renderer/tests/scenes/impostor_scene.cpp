#include "jage/renderer/impostor_scene.hpp"
#include "impostor_source.hpp"
#include "jage/core/command_part.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/derived_textures.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "jage/assets/model_material.hpp"
#include "jage/assets/model_reads.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/work.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/group_impostor.hpp"
#include "jage/renderer/impostor_preview.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "material_slots.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
// ---- the procedural tree --------------------------------------------------------------

namespace {
constexpr std::uint32_t kTreeAtlasWidth = 128, kTreeAtlasHeight = 64;
// bark on the left half (opaque, vertical streaks), leaves on the right half (ellipses, transparent between)
std::vector<std::uint8_t> tree_atlas() {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(kTreeAtlasWidth) * kTreeAtlasHeight * 4, 0);
    for (std::uint32_t y = 0; y < kTreeAtlasHeight; ++y) for (std::uint32_t x = 0; x < kTreeAtlasWidth / 2; ++x) {
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * kTreeAtlasWidth + x) * 4];
        const std::uint32_t streak = (x * 7u + (y / 9u) * 3u) % 11u;
        p[0] = static_cast<std::uint8_t>(84 + streak * 3); p[1] = static_cast<std::uint8_t>(58 + streak * 2); p[2] = static_cast<std::uint8_t>(38 + streak); p[3] = 255;
    }
    // leaves: ellipses at positions of a fixed linear congruential sequence
    std::uint32_t seed = 12345u;
    auto next = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed >> 16; };
    for (int leaf = 0; leaf < 34; ++leaf) {
        const std::int32_t cx = 64 + static_cast<std::int32_t>(next() % 64u), cy = static_cast<std::int32_t>(next() % 64u);
        const std::int32_t rx = 5 + static_cast<std::int32_t>(next() % 5u), ry = 3 + static_cast<std::int32_t>(next() % 3u);
        const std::uint8_t shade = static_cast<std::uint8_t>(next() % 40u);
        for (std::int32_t y = cy - ry; y <= cy + ry; ++y) for (std::int32_t x = cx - rx; x <= cx + rx; ++x) {
            if (x < 64 || x >= 128 || y < 0 || y >= 64) continue;
            const std::int32_t dx = x - cx, dy = y - cy;
            if (dx * dx * ry * ry + dy * dy * rx * rx > rx * rx * ry * ry) continue;
            std::uint8_t* p = &px[(static_cast<std::size_t>(y) * kTreeAtlasWidth + static_cast<std::size_t>(x)) * 4];
            p[0] = static_cast<std::uint8_t>(38 + shade / 2); p[1] = static_cast<std::uint8_t>(96 + shade); p[2] = static_cast<std::uint8_t>(30 + shade / 3); p[3] = 255;
        }
    }
    return px;
}
float dcos(double a) { return static_cast<float>(core::detmath::cos(a)); }
float dsin(double a) { return static_cast<float>(core::detmath::sin(a)); }
}  // namespace

assets::ImpostorPart make_impostor_tree() {
    assets::ImpostorPart part;
    assets::MeshPrimitive& p = part.mesh;
    p.name = "impostor-tree";
    constexpr double kTau = 6.283185307179586;
    // the trunk: eight sides from radius 0.12 at the ground to 0.06 at 1.6 m, bark on u 0..0.5
    constexpr int kSides = 8;
    for (int ring = 0; ring < 2; ++ring) {
        const float y = ring == 0 ? 0.0f : 1.6f, r = ring == 0 ? 0.12f : 0.06f;
        for (int s = 0; s <= kSides; ++s) {
            const double a = kTau * static_cast<double>(s) / kSides;
            const float c = dcos(a), sn = dsin(a);
            p.positions.push_back({c * r, y, sn * r});
            p.normals.push_back({c, 0.0f, sn});
            p.tangents.push_back({-sn, 0.0f, c, 1.0f});
            p.uv0.push_back({0.01f + 0.46f * static_cast<float>(s) / kSides, ring == 0 ? 0.97f : 0.03f});  // inside the bark half: bilinear and mips never reach the leaves
        }
    }
    for (int s = 0; s < kSides; ++s) {
        const std::uint32_t a = static_cast<std::uint32_t>(s), b = a + 1, c = a + kSides + 1, d = c + 1;
        const std::uint32_t idx[6] = {a, c, b, b, c, d};  // counter-clockwise seen from outside
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    // the crown: three tiers of five cards around the trunk, each facing out along its angle, leaves on u 0.5..1
    const float tier_y[3] = {1.25f, 1.7f, 2.1f}, tier_w[3] = {1.2f, 1.0f, 0.7f}, tier_h[3] = {0.75f, 0.65f, 0.5f}, tier_r[3] = {0.35f, 0.3f, 0.2f};
    for (int tier = 0; tier < 3; ++tier) for (int k = 0; k < 5; ++k) {
        const double a = kTau * static_cast<double>(k) / 5.0 + 0.6 * static_cast<double>(tier);
        const float c = dcos(a), sn = dsin(a);
        const assets::Vec3 centre{c * tier_r[tier], tier_y[tier], sn * tier_r[tier]};
        const assets::Vec3 along{-sn, 0.0f, c};  // the card spans the tangent direction and up
        const float l = std::sqrt(c * c + 0.36f + sn * sn);
        const assets::Vec3 normal{c / l, 0.6f / l, sn / l};  // outwards and up: foliage lit like a crown, not like flat cards
        const std::uint32_t base = static_cast<std::uint32_t>(p.positions.size());
        const float hw = tier_w[tier] * 0.5f, hh = tier_h[tier] * 0.5f;
        const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int i = 0; i < 4; ++i) {
            const float u = corners[i][0], v = corners[i][1];
            p.positions.push_back({centre.x + along.x * hw * u, centre.y + hh * v, centre.z + along.z * hw * u});
            p.normals.push_back(normal);
            p.tangents.push_back({along.x, 0.0f, along.z, 1.0f});
            p.uv0.push_back({0.535f + 0.225f * (u + 1.0f), 0.5f - 0.47f * v});  // inside the leaf half, off its border
        }
        const std::uint32_t idx[6] = {base, base + 2, base + 1, base, base + 3, base + 2};  // counter-clockwise seen from outside, as the normal
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    p.colors.assign(p.positions.size(), assets::Vec4{1, 1, 1, 1});
    p.bounds_min = p.bounds_max = p.positions[0];
    for (const assets::Vec3& v : p.positions) {
        p.bounds_min = {std::min(p.bounds_min.x, v.x), std::min(p.bounds_min.y, v.y), std::min(p.bounds_min.z, v.z)};
        p.bounds_max = {std::max(p.bounds_max.x, v.x), std::max(p.bounds_max.y, v.y), std::max(p.bounds_max.z, v.z)};
    }
    // the material: Lit, alpha-clipped atlas, double sided (leaves from both sides)
    assets::ImpostorSurface& s = part.surface;
    s.base_map.width = kTreeAtlasWidth; s.base_map.height = kTreeAtlasHeight; s.base_map.format = assets::PixelFormat::RGBA8; s.base_map.srgb = true;
    s.base_map.pixels = tree_atlas();
    s.alpha_clip = true;
    s.cutoff = 0.5f;
    s.double_sided = true;
    s.smoothness = 0.25f;
    return part;
}

// ---- the impostor scene -----------------------------------------------------------------

RenderSettings impostor_scene_settings(std::string_view profile) {
    RenderSettings s = test_scene_settings(profile);
    return s;
}

std::string impostor_scene_reference_path(std::string_view profile) {
    const std::string name = profile.empty() ? std::string("impostors.rgba") : "impostors-" + std::string(profile) + ".rgba";
    return platform::join(std::string(platform::parent_path(test_scene_reference_path())), name);
}

bool impostor_scene_matches_reference(std::span<const std::uint8_t> image, std::span<const std::uint8_t> reference, rhi::Backend backend) noexcept {
    if (image.size() != reference.size() || image.empty()) return false;
    if (backend == rhi::Backend::Metal) return rhi::compare_reference(image, reference, 4) == 0;
    std::size_t over = 0;
    for (std::size_t i = 0; i + 3 < image.size(); i += 4)
        for (std::size_t c = 0; c < 3; ++c) if (std::abs(static_cast<int>(image[i + c]) - static_cast<int>(reference[i + c])) > 4) { ++over; break; }
    return over * 200 <= image.size() / 4;
}

bool build_impostor_scene(Renderer& renderer, ecs::World& world, ImpostorScene& out, std::string& error, const RenderSettings& settings) {
    link_renderer_components();
    scene::link_builtin_components();
    const assets::ImpostorPart tree = make_impostor_tree();
    out.mesh_tree = renderer.meshes().add_primitive("impostor-scene/tree", tree.mesh);
    const std::uint32_t plane = renderer.meshes().add_primitive("impostor-scene/ground", make_plane(120, 8));
    if (out.mesh_tree == 0 || plane == 0) { error = "impostor scene meshes did not upload"; return false; }
    const std::uint32_t atlas = renderer.textures().add_rgba8("impostor-scene/tree-atlas", kTreeAtlasWidth, kTreeAtlasHeight, tree.surface.base_map.pixels, true);
    GpuMaterial bark;
    bark.base_map = atlas; bark.sampler = renderer.textures().sampler();
    bark.flags = kAlphaClip | kDoubleSided; bark.alpha_cutoff = 0.5f; bark.smoothness = 0.25f; bark.metallic = 0;
    out.material_tree = renderer.materials().add("impostor-scene/tree", bark, "Lit", false, true);
    GpuMaterial ground;
    ground.base_color[0] = 0.32f; ground.base_color[1] = 0.36f; ground.base_color[2] = 0.28f; ground.smoothness = 0.2f;
    const std::uint32_t ground_material = renderer.materials().add("impostor-scene/ground", ground, "Lit", false, false);
    // the tree's impostor at the profile's bake settings
    Impostor component;
    component.screen_fraction = 0.15f;
    const assets::ImpostorSettings bake = impostor_settings(component, settings);
    const auto start = std::chrono::steady_clock::now();
    if (!assets::bake_impostor(std::span<const assets::ImpostorPart>(&tree, 1), bake, out.blob, error)) return false;
    out.bake_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const auto encode_start = std::chrono::steady_clock::now();
    if (!assets::encode_impostor_textures(out.blob, shaders::default_profile(), out.textures, error)) return false;
    out.encode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - encode_start).count();
    out.impostor = renderer.add_impostor("impostor-scene/tree-impostor", out.blob, out.textures, renderer.materials().record(out.material_tree));
    if (out.impostor == 0xFFFFFFFFu) { error = "the impostor did not upload"; return false; }
    constexpr std::uint64_t kTreeMeshId = 0x7EE1, kTreeMaterialId = 0x7EE2, kGroundMeshId = 0x7EE3, kGroundMaterialId = 0x7EE4;
    renderer.bind_mesh(kTreeMeshId, out.mesh_tree);
    renderer.bind_material(kTreeMaterialId, out.material_tree);
    renderer.bind_mesh(kGroundMeshId, plane);
    renderer.bind_material(kGroundMaterialId, ground_material);
    out.impostor_key = impostor_key(kTreeMeshId, kTreeMaterialId, component);
    renderer.bind_impostor(out.impostor_key, out.impostor);
    {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity g = world.create(types);
        MeshRenderer* mr = world.get<MeshRenderer>(g);
        mr->mesh.id = kGroundMeshId; mr->material.id = kGroundMaterialId;
        out.entities.push_back(g);
    }
    // trees from near to far: a mesh, two in the cross-fade band, impostors beyond (a far row to the horizon)
    const float positions[][3] = {{-2.2f, 0, 3.0f}, {2.6f, 0, -5.5f}, {-3.2f, 0, -8.0f}, {4.5f, 0, -16}, {-5.0f, 0, -20}, {0.5f, 0, -24}, {-8, 0, -34}, {-1, 0, -38}, {6, 0, -42}, {12, 0, -55}, {-14, 0, -60}};
    for (std::size_t i = 0; i < std::size(positions); ++i) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>(), ecs::type_id<Impostor>()};
        const ecs::Entity t = world.create(types);
        scene::Transform* tr = world.get<scene::Transform>(t);
        tr->position = {positions[i][0], positions[i][1], positions[i][2]};
        tr->rotation = quat_from_euler_degrees(0, static_cast<float>(i) * 37.0f, 0);
        const float scale = 1.0f + 0.08f * static_cast<float>(i % 3);
        tr->scale = {scale, scale, scale};
        MeshRenderer* mr = world.get<MeshRenderer>(t);
        mr->mesh.id = kTreeMeshId; mr->material.id = kTreeMaterialId;
        mr->lod_fade_width = 0.35f;
        *world.get<Impostor>(t) = component;
        out.entities.push_back(t);
        out.trees.push_back(t);
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(extra);
        world.get<scene::Transform>(out.sun)->rotation = quat_from_euler_degrees(-40, 55, 0);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.5f); sun->color = {1, 0.95f, 0.85f, 1}; sun->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(extra);
        scene::Transform* tr = world.get<scene::Transform>(out.camera);
        tr->position = {0, 1.8f, 9};
        tr->rotation = quat_from_euler_degrees(-5, 0, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 50; cam->clear_color = {0.45f, 0.55f, 0.7f, 1}; cam->clear_flags = CameraClearFlags::SolidColor; cam->msaa = 4; cam->far_plane = 300;
    }
    world.advance_tick();
    return true;
}

namespace {

// ---- test-scene probes ----------------------------------------------------------------

// The impostor scene: far trees draw as impostors, band ones cross-fade, two frames are equal.
bool probe_impostors() {
    constexpr std::string_view kProbe = "impostors";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;  // no image on the null backend
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    const RenderSettings settings = impostor_scene_settings();
    ImpostorScene is;
    if (!build_impostor_scene(renderer, world, is, error, settings)) return probe_failed(kProbe, "scene: " + error);
    std::vector<std::uint8_t> first, second, ref;
    if (!renderer.render_to_image(world, settings, first, error)) return probe_failed(kProbe, "first frame: " + error);
    const RenderStats st = renderer.stats();
    if (st.impostors < 6 || st.impostor_draws == 0 || st.impostor_shadow_draws == 0 || st.lod_fading == 0)
        return probe_failed(kProbe, std::to_string(st.impostors) + " impostors (6 expected), " + std::to_string(st.impostor_draws) + " draws, " + std::to_string(st.impostor_shadow_draws) + " shadow draws, " + std::to_string(st.lod_fading) + " fading");
    if (!renderer.render_to_image(world, settings, second, error)) return probe_failed(kProbe, "second frame: " + error);
    if (!probe_frames_equal(kProbe, "impostors", first, second, settings.width)) return false;
    if (!platform::read_file(impostor_scene_reference_path(), ref)) return probe_failed(kProbe, "cannot read the reference " + impostor_scene_reference_path());
    if (!impostor_scene_matches_reference(first, ref, dev->capabilities().backend)) return probe_failed(kProbe, "the frame does not match " + impostor_scene_reference_path() + ", " + rhi::describe_difference(first, ref, settings.width));
    return true;
}

// Every impostor entry compiles in the low profile: no non-uniform resource index, no diagnostics.
bool probe_impostors_low_profile() {
    const std::string lib = shaders::engine_library_path();
    RenderSettings s = impostor_scene_settings("low");
    GpuMaterial m;
    const std::uint32_t profile_variant = impostor_variant(s, m, false, true);
    const std::uint32_t every = profile_variant | kImpostorBlend | kImpostorParallax | kImpostorMarch | kImpostorSphere | kLitLodFade | kLitDebug | kLitProbeBlend | kLitVertexLights;
    for (const std::uint32_t v : {profile_variant, every}) {
        const std::string generic = "<" + std::to_string(v & ~static_cast<std::uint32_t>(kLitSpecialised)) + ">";
        const std::pair<std::string, shaders::Stage> entries[] = {{"vsImpostor" + generic, shaders::Stage::Vertex}, {"fsImpostor" + generic, shaders::Stage::Fragment}, {"fsImpostorDepthNormals" + generic, shaders::Stage::Fragment},
                                                                  {"vsImpostorShadow" + generic, shaders::Stage::Vertex}, {"fsImpostorShadow" + generic, shaders::Stage::Fragment}};
        for (const auto& [entry, stage] : entries) {
            shaders::CompileRequest req;
            req.source_path = platform::join(platform::join(lib, "renderer"), "impostor.slang");
            req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
            req.entry = entry;
            req.stage = stage;
            req.target = shaders::Target::Spirv;
            req.profile = "low";
            if (!probe_compiles_clean("impostors-low-profile", req)) return false;
        }
    }
    return true;
}

// Builds a Lit shader graph with thin-surface translucency and terrain base blend for capture probes and bench scenes.
shadergraph::Graph make_impostor_probe_graph(bool with_terrain_blend, std::string& error) {
    namespace sg = shadergraph;
    namespace json = core::json;
    sg::Graph g = sg::new_graph("impostor-probe-foliage", sg::TargetMaterial::Lit);
    sg::Property c;
    c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color;
    c.hdr = true; c.value = {0.22f, 0.52f, 0.16f, 1.0f};
    c.id = "p0";
    g.properties.push_back(c);
    std::string pn, pos, nrm, cf;
    json::Object po; po.emplace_back("property", json::Value("p0"));
    if (!sg::add_node(g, "Property", 0, 0, json::Value(std::move(po)), pn, error)) return g;
    json::Object ps, ns; ps.emplace_back("space", json::Value("world")); ns.emplace_back("space", json::Value("world"));
    if (!sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error)) return g;
    if (!sg::add_node(g, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error)) return g;
    json::Object cfs;
    cfs.emplace_back("function", json::Value("FoliageTrans"));
    cfs.emplace_back("source_type", json::Value("string"));
    const std::string body = with_terrain_blend
        ? "float tb = sg_terrain_base_blend(PositionWS, NormalWS, 1.2, 0.8, 0.6, 0.5); Out = sg_light_translucency(PositionWS, NormalWS, 0.3, 2.0, 1.0, 0.2, 0.7) * BaseColor * (0.85 + tb * 0.0);"
        : "Out = sg_light_translucency(PositionWS, NormalWS, 0.3, 2.0, 1.0, 0.2, 0.7) * BaseColor * 0.85;";
    cfs.emplace_back("body", json::Value(body));
    auto port = [](std::int64_t id, const char* name) {
        json::Object pt; pt.emplace_back("id", json::Value(id)); pt.emplace_back("name", json::Value(name)); pt.emplace_back("type", json::Value("vector3"));
        return json::Value(std::move(pt));
    };
    json::Array ins, outs;
    ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS")); ins.push_back(port(2, "BaseColor"));
    outs.push_back(port(3, "Out"));
    cfs.emplace_back("inputs", json::Value(std::move(ins)));
    cfs.emplace_back("outputs", json::Value(std::move(outs)));
    if (!sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(cfs)), cf, error)) return g;
    std::string b_base, b_emi;
    for (const std::string& id : g.fragment_blocks) {
        if (const sg::Node* n = g.find_node(id); n != nullptr) {
            if (n->setting("descriptor") == "SurfaceDescription.BaseColor") b_base = id;
            if (n->setting("descriptor") == "SurfaceDescription.Emission") b_emi = id;
        }
    }
    if (b_emi.empty()) (void)sg::add_block(g, "SurfaceDescription.Emission", b_emi, error);
    (void)sg::connect(g, pn, 0, b_base, 0, error);
    (void)sg::connect(g, pos, 0, cf, 0, error);
    (void)sg::connect(g, nrm, 0, cf, 1, error);
    (void)sg::connect(g, pn, 0, cf, 2, error);
    (void)sg::connect(g, cf, 3, b_emi, 0, error);
    return g;
}

// Probe renderer/impostor-capture: GPU capture of a mixed Lit + ShaderGraph plant, encoding, and deterministic rendering.
bool probe_impostor_capture() {
    constexpr std::string_view kProbe = "impostor-capture";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null || dev->capabilities().binding == rhi::BindingModel::TextureSlots) return true;
    const jobs::ScopedStart pool;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    link_renderer_components();
    scene::link_builtin_components();

    const assets::ImpostorPart tree = make_impostor_tree();
    const shadergraph::Graph g = make_impostor_probe_graph(true, error);
    if (!error.empty()) return probe_failed(kProbe, "graph: " + error);
    std::vector<std::string> mat_issues;
    const std::uint32_t m_leaf = add_graph_material(renderer.materials(), renderer.textures(), "probe/impcap-leaf", g, "probe/impcap-leaf",
                                                    shadergraph::default_material(g, "probe/impcap-leaf", "probe/impcap-leaf"), {}, shadergraph::GenerateOptions{}, mat_issues);
    GpuMaterial trunk_mat;
    trunk_mat.base_color[0] = 0.25f; trunk_mat.base_color[1] = 0.16f; trunk_mat.base_color[2] = 0.10f;
    trunk_mat.smoothness = 0.15f;
    const std::uint32_t m_trunk = renderer.materials().add("probe/impcap-trunk", trunk_mat, "Lit", false, false);
    if (m_leaf == 0xFFFFFFFFu || m_trunk == 0xFFFFFFFFu) return probe_failed(kProbe, "capture materials did not register");

    ImpostorCapturePart parts[2];
    parts[0].mesh = make_cube(0.5f);
    parts[0].material = m_trunk;
    parts[1].mesh = tree.mesh;
    parts[1].material = m_leaf;
    parts[1].double_sided = true;
    assets::ImpostorSettings bake;
    bake.frames = 8; bake.frame_size = 64; bake.supersample = 2;
    assets::ImpostorBlob blob;
    std::vector<std::string> cap_issues;
    if (!renderer.capture_impostor(parts, bake, blob, error, &cap_issues)) return probe_failed(kProbe, "capture: " + error);
    if (blob.covered_texels == 0 || blob.transmission_scale <= 0.5f || blob.terrain_blend[0] <= 0.5f)
        return probe_failed(kProbe, "capture header values missing (covered=" + std::to_string(blob.covered_texels) + ", T=" + std::to_string(blob.transmission_scale) + ", tb=" + std::to_string(blob.terrain_blend[0]) + ")");
    const std::uint32_t imp_h = renderer.add_impostor("probe/impcap-impostor", blob);
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("probe/impcap-mesh", tree.mesh);
    if (imp_h == 0xFFFFFFFFu || mesh_h == 0) return probe_failed(kProbe, "upload failed");

    constexpr std::uint64_t kMeshId = 0x710C01, kMatId = 0x710C02;
    renderer.bind_mesh(kMeshId, mesh_h);
    renderer.bind_material(kMatId, m_leaf);
    Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 8; ic.frame_size = 64;
    renderer.bind_impostor(impostor_key(kMeshId, kMatId, ic), imp_h);
    ecs::World world;
    const ecs::Entity obj = world.create<scene::Transform, MeshRenderer, Impostor>();
    world.get<MeshRenderer>(obj)->mesh.id = kMeshId;
    world.get<MeshRenderer>(obj)->material.id = kMatId;
    *world.get<Impostor>(obj) = ic;
    const ecs::Entity sun = world.create<scene::Transform, Light>();
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-20, 175, 0);
    world.get<Light>(sun)->kind = LightKind::Directional; set_reference_intensity(*world.get<Light>(sun), 2.0f); world.get<Light>(sun)->shadows = false;
    const ecs::Entity cam = world.create<scene::Transform, Camera>();
    world.get<scene::Transform>(cam)->position = {0, 2.2f, 12.0f};
    world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(-6, 0, 0);
    world.get<Camera>(cam)->fov = 35; world.get<Camera>(cam)->msaa = 1;
    world.get<Camera>(cam)->clear_flags = CameraClearFlags::SolidColor; world.get<Camera>(cam)->clear_color = {0, 0, 0, 1};
    world.advance_tick();

    RenderSettings rs = test_scene_settings();
    rs.width = rs.height = 128;
    std::vector<std::uint8_t> first, second;
    if (!renderer.render_to_image(world, rs, first, error)) return probe_failed(kProbe, "first frame: " + error);
    const RenderStats st = renderer.stats();
    if (st.impostors != 1 || st.impostor_draws == 0) return probe_failed(kProbe, "expected 1 impostor draw");
    if (!renderer.render_to_image(world, rs, second, error)) return probe_failed(kProbe, "second frame: " + error);
    return probe_frames_equal(kProbe, "impostor-capture", first, second, rs.width);
}

// Probe renderer/impostor-march: off-grid silhouette, shadow draw and deterministic rendering against the mesh.
bool probe_impostor_march() {
    constexpr std::string_view kProbe = "impostor-march";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    const jobs::ScopedStart pool;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    link_renderer_components();
    scene::link_builtin_components();

    const assets::ImpostorPart tree = make_impostor_tree();
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("probe/impmarch-tree", tree.mesh);
    const std::uint32_t ground_h = renderer.meshes().add_primitive("probe/impmarch-ground", make_plane(40, 4));
    const std::uint32_t atlas_h = renderer.textures().add_rgba8("probe/impmarch-atlas", kTreeAtlasWidth, kTreeAtlasHeight, tree.surface.base_map.pixels, true);
    GpuMaterial tree_mat;
    tree_mat.base_map = atlas_h; tree_mat.sampler = renderer.textures().sampler();
    tree_mat.flags = kAlphaClip | kDoubleSided; tree_mat.alpha_cutoff = 0.5f; tree_mat.smoothness = 0.25f;
    const std::uint32_t m_tree = renderer.materials().add("probe/impmarch-tree-mat", tree_mat, "Lit", false, true);
    GpuMaterial ground_mat;
    ground_mat.base_color[0] = 0.3f; ground_mat.base_color[1] = 0.34f; ground_mat.base_color[2] = 0.28f; ground_mat.smoothness = 0.2f;
    const std::uint32_t m_ground = renderer.materials().add("probe/impmarch-ground-mat", ground_mat, "Lit", false, false);
    assets::ImpostorSettings bake; bake.frames = 12; bake.frame_size = 128;
    assets::ImpostorBlob blob;
    if (!assets::bake_impostor(std::span<const assets::ImpostorPart>(&tree, 1), bake, blob, error)) return probe_failed(kProbe, "bake: " + error);
    const std::uint32_t imp_h = renderer.add_impostor("probe/impmarch-imp", blob, renderer.materials().record(m_tree));
    if (imp_h == 0xFFFFFFFFu) return probe_failed(kProbe, "upload failed");

    constexpr std::uint64_t kTreeMesh = 0x710D01, kTreeMat = 0x710D02, kGndMesh = 0x710D03, kGndMat = 0x710D04;
    renderer.bind_mesh(kTreeMesh, mesh_h); renderer.bind_material(kTreeMat, m_tree);
    renderer.bind_mesh(kGndMesh, ground_h); renderer.bind_material(kGndMat, m_ground);
    Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 12; ic.frame_size = 128;
    renderer.bind_impostor(impostor_key(kTreeMesh, kTreeMat, ic), imp_h);

    ecs::World world;
    const ecs::Entity gnd = world.create<scene::Transform, MeshRenderer>();
    world.get<MeshRenderer>(gnd)->mesh.id = kGndMesh; world.get<MeshRenderer>(gnd)->material.id = kGndMat;
    const ecs::Entity obj = world.create<scene::Transform, MeshRenderer, Impostor>();
    world.get<MeshRenderer>(obj)->mesh.id = kTreeMesh; world.get<MeshRenderer>(obj)->material.id = kTreeMat;
    *world.get<Impostor>(obj) = ic;
    const ecs::Entity sun = world.create<scene::Transform, Light>();
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-38, 42, 0);
    world.get<Light>(sun)->kind = LightKind::Directional; set_reference_intensity(*world.get<Light>(sun), 2.5f); world.get<Light>(sun)->shadows = true;
    const ecs::Entity cam = world.create<scene::Transform, Camera>();
    world.get<scene::Transform>(cam)->position = {6.5f, 2.6f, 11.2f};
    world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(-7, 30, 0);
    world.get<Camera>(cam)->fov = 35; world.get<Camera>(cam)->msaa = 1;
    world.get<Camera>(cam)->clear_flags = CameraClearFlags::SolidColor; world.get<Camera>(cam)->clear_color = {0.4f, 0.5f, 0.65f, 1};
    world.advance_tick();

    RenderSettings rs = test_scene_settings();
    rs.width = 256; rs.height = 256;
    std::vector<std::uint8_t> first, second;
    if (!renderer.render_to_image(world, rs, first, error)) return probe_failed(kProbe, "first frame: " + error);
    const RenderStats st = renderer.stats();
    if (st.impostors != 1 || st.impostor_draws == 0 || st.impostor_shadow_draws == 0)
        return probe_failed(kProbe, "expected impostor and shadow draws");
    if (!renderer.render_to_image(world, rs, second, error)) return probe_failed(kProbe, "second frame: " + error);
    return probe_frames_equal(kProbe, "impostor-march", first, second, rs.width);
}

// Bench scene renderer/impostors: forest patch of translucent impostors (or meshes) at a chosen distance and tier.
core::BenchOutcome run_impostors_bench(core::BenchSession& session, const void*, std::string& error) {
    std::int64_t distance = 100, count = 64;
    if (!session.integer("distance", 20, 400, distance, error)) return core::BenchOutcome::BadInput;
    if (!session.integer("count", 1, 1024, count, error)) return core::BenchOutcome::BadInput;
    const std::string_view tier = session.text("tier");
    if (tier != "high" && tier != "medium" && tier != "low" && tier != "deck") { error = "tier: high, medium, low or deck"; return core::BenchOutcome::BadInput; }
    const std::string_view mode = session.text("mode");
    if (mode != "impostor" && mode != "mesh") { error = "mode: impostor or mesh"; return core::BenchOutcome::BadInput; }

    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<rhi::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    link_renderer_components();
    scene::link_builtin_components();

    RenderSettings settings = test_scene_settings();
    std::vector<std::string> set_issues;
    const std::string_view preset_name = tier == "deck" ? std::string_view("low") : tier;
    if (preset_name == "low" || preset_name == "medium") render_settings_from_json(quality_preset(preset_name), settings, set_issues);
    settings.scene_clipmap = SceneClipmapTier::Off;
    settings.contact_shadows = ContactShadowsTier::Off;
    settings.ambient_occlusion = AmbientOcclusionForm::Off;
    settings.msaa = 1;
    if (tier == "high" || tier == "medium") settings.depth_normals_prepass = true;
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    settings.impostors = (mode == "impostor");

    const assets::ImpostorPart tree = make_impostor_tree();
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("bench/imp-tree", tree.mesh);
    const std::uint32_t ground_h = renderer.meshes().add_primitive("bench/imp-ground", make_plane(600.0f, 16));
    if (mesh_h == 0 || ground_h == 0) { error = "bench meshes did not upload"; return core::BenchOutcome::Failed; }
    GpuMaterial ground_mat;
    ground_mat.base_color[0] = 0.28f; ground_mat.base_color[1] = 0.32f; ground_mat.base_color[2] = 0.24f; ground_mat.smoothness = 0.2f;
    const std::uint32_t m_ground = renderer.materials().add("bench/imp-ground-mat", ground_mat, "Lit", false, false);

    Impostor ic;
    ic.screen_fraction = 1.0f;
    const assets::ImpostorSettings bake = impostor_settings(ic, settings);
    assets::ImpostorBlob blob;
    assets::ImpostorTextures textures;
    std::uint32_t m_tree = 0xFFFFFFFFu;
    double capture_ms = 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    if (dev->capabilities().binding != rhi::BindingModel::TextureSlots && dev->capabilities().backend != rhi::Backend::Null) {
        const shadergraph::Graph g = make_impostor_probe_graph(false, error);
        if (!error.empty()) return core::BenchOutcome::Failed;
        std::vector<std::string> mi;
        m_tree = add_graph_material(renderer.materials(), renderer.textures(), "bench/imp-leaf", g, "bench/imp-leaf",
                                    shadergraph::default_material(g, "bench/imp-leaf", "bench/imp-leaf"), {}, shadergraph::GenerateOptions{}, mi);
        if (m_tree == 0xFFFFFFFFu) { error = "bench graph material failed"; return core::BenchOutcome::Failed; }
        ImpostorCapturePart cp;
        cp.mesh = tree.mesh; cp.material = m_tree; cp.double_sided = true;
        std::vector<std::string> ci;
        if (!renderer.capture_impostor(std::span<const ImpostorCapturePart>(&cp, 1), bake, blob, error, &ci)) return core::BenchOutcome::Failed;
    } else {
        const std::uint32_t atlas_h = renderer.textures().add_rgba8("bench/imp-atlas", kTreeAtlasWidth, kTreeAtlasHeight, tree.surface.base_map.pixels, true);
        GpuMaterial tm;
        tm.base_map = atlas_h; tm.sampler = renderer.textures().sampler();
        tm.flags = kAlphaClip | kDoubleSided; tm.alpha_cutoff = 0.5f; tm.smoothness = 0.25f;
        m_tree = renderer.materials().add("bench/imp-tree-lit", tm, "Lit", false, true);
        if (!assets::bake_impostor(std::span<const assets::ImpostorPart>(&tree, 1), bake, blob, error)) return core::BenchOutcome::Failed;
    }
    capture_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const auto t1 = std::chrono::steady_clock::now();
    const std::string_view enc_profile = (tier == "low" || tier == "deck") ? std::string_view("low") : std::string_view("desktop");
    if (!assets::encode_impostor_textures(blob, enc_profile, textures, error)) return core::BenchOutcome::Failed;
    const double encode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    const std::uint32_t imp_h = renderer.add_impostor("bench/imp-tree-imp", blob, textures, renderer.materials().record(m_tree));
    if (imp_h == 0xFFFFFFFFu) { error = "bench impostor upload failed"; return core::BenchOutcome::Failed; }

    constexpr std::uint64_t kTreeMesh = 0x710B01, kTreeMat = 0x710B02, kGndMesh = 0x710B03, kGndMat = 0x710B04;
    renderer.bind_mesh(kTreeMesh, mesh_h); renderer.bind_material(kTreeMat, m_tree);
    renderer.bind_mesh(kGndMesh, ground_h); renderer.bind_material(kGndMat, m_ground);
    renderer.bind_impostor(impostor_key(kTreeMesh, kTreeMat, ic), imp_h);

    ecs::World world;
    const ecs::Entity gnd = world.create<scene::Transform, MeshRenderer>();
    world.get<MeshRenderer>(gnd)->mesh.id = kGndMesh; world.get<MeshRenderer>(gnd)->material.id = kGndMat;
    const std::int64_t cols = std::max<std::int64_t>(1, static_cast<std::int64_t>(std::sqrt(static_cast<double>(count)) + 0.5));
    const std::int64_t rows = (count + cols - 1) / cols;
    const float spacing = std::max(4.5f, static_cast<float>(distance) * 0.06f);
    for (std::int64_t i = 0; i < count; ++i) {
        const std::int64_t col = i % cols, row = i / cols;
        const float x = (static_cast<float>(col) - 0.5f * static_cast<float>(cols - 1)) * spacing + ((row & 1) ? spacing * 0.35f : 0.0f);
        const float z = -static_cast<float>(distance) - (static_cast<float>(row) - 0.5f * static_cast<float>(rows - 1)) * spacing;
        const ecs::Entity e = world.create<scene::Transform, MeshRenderer, Impostor>();
        scene::Transform* tr = world.get<scene::Transform>(e);
        tr->position = {x, 0.0f, z};
        tr->rotation = quat_from_euler_degrees(0.0f, static_cast<float>((i * 47) % 360), 0.0f);
        const float sc = 1.0f + 0.1f * static_cast<float>(i % 4);
        tr->scale = {sc, sc, sc};
        world.get<MeshRenderer>(e)->mesh.id = kTreeMesh;
        world.get<MeshRenderer>(e)->material.id = kTreeMat;
        *world.get<Impostor>(e) = ic;
    }
    const ecs::Entity sun = world.create<scene::Transform, Light>();
    world.get<scene::Transform>(sun)->rotation = quat_from_euler_degrees(-28, 155, 0);
    world.get<Light>(sun)->kind = LightKind::Directional; set_reference_intensity(*world.get<Light>(sun), 2.5f); world.get<Light>(sun)->shadows = true;
    const ecs::Entity cam = world.create<scene::Transform, Camera>();
    world.get<scene::Transform>(cam)->position = {0.0f, 3.0f, 0.0f};
    world.get<scene::Transform>(cam)->rotation = quat_from_euler_degrees(-1.5f, 0.0f, 0.0f);
    world.get<Camera>(cam)->fov = 55; world.get<Camera>(cam)->far_plane = 600;
    world.get<Camera>(cam)->clear_flags = CameraClearFlags::SolidColor; world.get<Camera>(cam)->clear_color = {0.45f, 0.58f, 0.78f, 1};
    world.advance_tick();

    const std::uint32_t fw = blob.frame_width > 0 ? blob.frame_width : blob.settings.frame_size;
    const std::uint32_t fh = blob.frame_height > 0 ? blob.frame_height : blob.settings.frame_size;
    const double crop_share = static_cast<double>(fw) * static_cast<double>(fh) / (static_cast<double>(blob.settings.frame_size) * static_cast<double>(blob.settings.frame_size));
    session.fact("distance", core::json::Value(distance));
    session.fact("count", core::json::Value(count));
    session.fact("tier", core::json::Value(std::string(tier)));
    session.fact("mode", core::json::Value(std::string(mode)));
    session.fact("gpu_bytes", core::json::Value(static_cast<std::int64_t>(assets::impostor_texture_bytes(textures))));
    session.fact("crop_share", core::json::Value(crop_share));
    session.fact("capture_ms", core::json::Value(capture_ms));
    session.fact("encode_ms", core::json::Value(encode_ms));
    return run_bench_frames(session, *dev, renderer, world, settings, {}, error);
}

constexpr core::BenchParameter kImpostorBenchParams[] = {
    {"distance", "100", "centre distance of the tree patch in metres, 20 to 400"},
    {"count", "64", "number of trees in the patch, 1 to 1024"},
    {"tier", "high", "quality tier: high, medium, low or deck"},
    {"mode", "impostor", "impostor or mesh (forces impostors or draws meshes for comparison)"},
};

}  // namespace
}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("impostors", "renderer", &jage::renderer::probe_impostors);
JAGE_TEST_SCENE_PROBE("impostors-low-profile", "renderer", &jage::renderer::probe_impostors_low_profile);
JAGE_TEST_SCENE_PROBE("impostor-capture", "renderer", &jage::renderer::probe_impostor_capture);
JAGE_TEST_SCENE_PROBE("impostor-march", "renderer", &jage::renderer::probe_impostor_march);
JAGE_BENCH_SCENE({
    .name = "renderer/impostors",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "octahedral impostors over a translucent tree patch at a chosen distance and quality tier",
    .steps = 240,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = {},
    .parameters = jage::renderer::kImpostorBenchParams,
    .run = &jage::renderer::run_impostors_bench,
});

namespace jage::renderer {
namespace {
bool tree_option(std::string_view key, std::string_view value, assets::ImpostorSettings& tree_settings) {
    if (key == "--frames") tree_settings.frames = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
    else if (key == "--frame-size") tree_settings.frame_size = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
    else if (key == "--supersample") tree_settings.supersample = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
    else if (key == "--layout") { if (!assets::parse_impostor_layout(value, tree_settings.layout)) { std::printf("--layout takes hemisphere or sphere\n"); return false; } }
    else return false;
    return true;
}
}  // namespace

JAGE_REGISTER(impostor_sources, ImpostorSource{"test-tree", &make_impostor_tree, &tree_option});
JAGE_REGISTER(core::command_parts, core::CommandPart{"impostor", "bake|inspect", "test-tree [--frames N] [--frame-size N] [--layout hemisphere|sphere] [--supersample N] [--profile <name>] [--out <dir>] [--report <file>] [--progress]", nullptr,
                                                    {.values = "frames frame-size layout supersample"}});
}  // namespace jage::renderer
