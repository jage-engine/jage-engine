#include "jage/core/command_part.hpp"
#include "jage/renderer/preview.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/assets/image.hpp"
#include "jage/renderer/test_scene.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/schema/schema.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::renderer {
namespace {
ecs::Entity spawn(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}
}  // namespace

RenderSettings test_scene_settings() { return preview_settings(); }

RenderSettings test_scene_settings(std::string_view profile) {
    RenderSettings s = test_scene_settings();
    std::vector<std::string> issues;
    render_settings_from_json(renderer_profile_defaults(profile), s, issues);
    s.scene_clipmap = SceneClipmapTier::Off;
    s.depth_normals_prepass = false;
    s.contact_shadows = ContactShadowsTier::Off;
    s.low_forms = s.low_forms || shaders::profile_rules(profile).low_variant;
    s.render_scale = 1;  // the profile references pin the lit path at the frame's size; the scale has its own test
    s.mesh_lod_threshold = static_cast<float>(unscaled_height(s)) / 1080.0f;  // the desktop reference's geometry at every tier
    return s;
}

std::string test_scene_reference_path(std::string_view profile) {
    const std::string name = profile.empty() ? std::string("test-scene.rgba") : "test-scene-" + std::string(profile) + ".rgba";
    if (std::string env; platform::get_env("JAGE_RENDERER_REFERENCE_DIR", env)) return platform::join(env, name);
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../../engine/renderer/tests/ref", "../../../engine/renderer/tests/ref", "../../../../engine/renderer/tests/ref"}) { const std::string n = platform::normalize(platform::join(exe, rel)); if (platform::is_directory(platform::join(n, ".."))) return platform::join(n, name); }
    return platform::normalize(platform::join(platform::join(exe, "../../engine/renderer/tests/ref"), name));
}

std::string test_scene_reference_path(std::string_view profile, rhi::Backend backend) {
    std::string p = test_scene_reference_path(profile);
    p.insert(p.size() - 5, rhi::reference_suffix(backend));
    return p;
}

bool build_test_scene(Renderer& renderer, ecs::World& world, TestScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    // meshes with LOD chains: the sphere gets three levels so the LOD test can see them switch
    out.mesh_cube = renderer.meshes().add_primitive("test/cube", make_cube(1));
    {
        assets::MeshBlob blob;
        for (const std::uint32_t seg : {32u, 16u, 8u}) { assets::LodLevel l; l.mesh = make_sphere(0.5f, seg, seg / 2); l.screen_fraction = seg == 32 ? 1.0f : seg == 16 ? 0.25f : 0.08f; blob.lods.push_back(std::move(l)); }
        out.mesh_sphere = renderer.meshes().add("test/sphere", blob);
    }
    out.mesh_plane = renderer.meshes().add_primitive("test/plane", make_plane(12, 4));
    if (out.mesh_cube == 0 || out.mesh_sphere == 0 || out.mesh_plane == 0) { error = "test scene meshes did not upload"; return false; }
    const std::vector<std::uint8_t> checker = make_checker(64, 8);
    const std::uint32_t checker_tex = renderer.textures().add_rgba8("test/checker", 64, 64, checker, true);
    // materials in shader order
    auto add_material = [&](const char* key, const char* shader, auto fill) { GpuMaterial m; m.sampler = renderer.textures().sampler(); fill(m); const bool transparent = (m.flags & kTransparent) != 0, both = (m.flags & kDoubleSided) != 0; out.materials.push_back(renderer.materials().add(key, m, shader, transparent, both)); };
    add_material("test/lit", "Lit", [&](GpuMaterial& m) { m.base_color[0] = 0.8f; m.base_color[1] = 0.25f; m.base_color[2] = 0.2f; m.metallic = 0.1f; m.smoothness = 0.6f; });
    add_material("test/lit-specular", "Lit", [&](GpuMaterial& m) { m.base_color[0] = 0.9f; m.base_color[1] = 0.8f; m.base_color[2] = 0.3f; m.flags |= kSpecularWorkflow; m.specular_color[0] = 0.9f; m.specular_color[1] = 0.7f; m.specular_color[2] = 0.3f; m.smoothness = 0.8f; });
    add_material("test/simple-lit", "SimpleLit", [&](GpuMaterial& m) { m.base_color[0] = 0.3f; m.base_color[1] = 0.6f; m.base_color[2] = 0.9f; m.smoothness = 0.3f; m.base_map = checker_tex; });
    add_material("test/unlit", "Unlit", [&](GpuMaterial& m) { m.base_color[0] = 0.2f; m.base_color[1] = 0.9f; m.base_color[2] = 0.4f; m.flags |= kUnlit; });
    add_material("test/toon", "Toon", [&](GpuMaterial& m) { m.base_color[0] = 0.9f; m.base_color[1] = 0.5f; m.base_color[2] = 0.8f; m.smoothness = 0.5f; m.stylised[0] = 3; m.stylised[1] = 0.06f; m.flags |= kOutline; m.emission_color[0] = 0.05f; m.emission_color[1] = 0.02f; m.emission_color[2] = 0.08f; m.emission_color[3] = 1; });
    add_material("test/flat", "Flat", [&](GpuMaterial& m) { m.base_color[0] = 0.7f; m.base_color[1] = 0.7f; m.base_color[2] = 0.75f; m.stylised[3] = 1; m.smoothness = 0.2f; });
    add_material("test/transparent", "Lit", [&](GpuMaterial& m) { m.base_color[0] = 0.2f; m.base_color[1] = 0.5f; m.base_color[2] = 1.0f; m.base_color[3] = 0.45f; m.flags |= kTransparent; m.smoothness = 0.9f; });
    add_material("test/clip", "Lit", [&](GpuMaterial& m) { m.base_map = checker_tex; m.flags |= kAlphaClip | kDoubleSided; m.alpha_cutoff = 0.5f; m.smoothness = 0.4f; });
    add_material("test/ground", "Lit", [&](GpuMaterial& m) { m.base_color[0] = 0.35f; m.base_color[1] = 0.36f; m.base_color[2] = 0.38f; m.smoothness = 0.25f; m.base_map = checker_tex; m.tiling_offset[0] = 2; m.tiling_offset[1] = 2; });
    // asset ids: synthetic, bound directly
    std::uint64_t next_id = 1000;
    auto renderer_entity = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t material, std::uint32_t layers) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = spawn(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = layers;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
        out.entities.push_back(e);
        return e;
    };
    (void)renderer_entity({0, 0, 0}, {}, {1, 1, 1}, out.mesh_plane, out.materials[8], 1);
    const float xs[8] = {-3.5f, -2.5f, -1.5f, -0.5f, 0.5f, 1.5f, 2.5f, 3.5f};
    for (int i = 0; i < 8; ++i) {
        const bool sphere = i % 2 == 1 || i == 4;  // the toon sphere: an inverted hull needs smooth normals to show
        (void)renderer_entity({xs[i], 0.5f, 0}, quat_from_euler_degrees(0, static_cast<float>(i) * 20, 0), {1, 1, 1}, sphere ? out.mesh_sphere : out.mesh_cube, out.materials[static_cast<std::size_t>(i)], 1);
    }
    // a child under a parent to exercise the transform chain, and a ShadowsOnly cube
    {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity parent = spawn(world, {0, 1.5f, -2}, {}, {1, 1, 1}, {});
        const ecs::Entity child = spawn(world, {0, 0.75f, 0}, {}, {0.5f, 0.5f, 0.5f}, extra);
        (void)ecs::set_parent(world, child, parent);
        MeshRenderer* mr = world.get<MeshRenderer>(child);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = 1;
        renderer.bind_mesh(mr->mesh.id, out.mesh_cube);
        renderer.bind_material(mr->material.id, out.materials[1]);
        out.entities.push_back(child);
        // a caster the camera does not draw: its shadow without its cube
        const ecs::Entity hidden = renderer_entity({0, 3, 0}, {}, {1, 1, 1}, out.mesh_cube, out.materials[0], 1);
        world.get<MeshRenderer>(hidden)->shadow_casting_mode = ShadowCastingMode::ShadowsOnly;
    }
    // far spheres for the LOD levels
    (void)renderer_entity({-4, 0.5f, -20}, {}, {1, 1, 1}, out.mesh_sphere, out.materials[0], 1);
    (void)renderer_entity({4, 0.5f, -60}, {}, {1, 1, 1}, out.mesh_sphere, out.materials[0], 1);
    // lights: sun, a warm lamp, a spot
    {
        const ecs::TypeId extra[] = {ecs::type_id<Light>()};
        out.sun = spawn(world, {0, 10, 0}, quat_from_euler_degrees(-35, 70, 0), {1, 1, 1}, extra);  // low side light: shadows fall across the row and onto open ground
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.5f); sun->color = {1, 0.95f, 0.85f, 1}; sun->shadows = true;
        out.lamp = spawn(world, {-1.5f, 1.8f, 1.5f}, {}, {1, 1, 1}, extra);
        Light* lamp = world.get<Light>(out.lamp);
        lamp->kind = LightKind::Point; set_reference_intensity(*lamp, 6); lamp->range = 5; lamp->color = {1, 0.6f, 0.3f, 1}; lamp->shadows = true;
        out.spot = spawn(world, {2.5f, 3, 2}, quat_from_euler_degrees(-60, 0, 0), {1, 1, 1}, extra);
        Light* spot = world.get<Light>(out.spot);
        spot->kind = LightKind::Spot; set_reference_intensity(*spot, 12); spot->range = 8; spot->spot_angle = 40; spot->color = {0.5f, 0.7f, 1, 1}; spot->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = spawn(world, {0, 2.2f, 6.5f}, quat_from_euler_degrees(-14, 0, 0), {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 55; cam->layers = 1; cam->clear_color = {0.09f, 0.1f, 0.13f, 1}; cam->msaa = 4;
    }
    world.advance_tick();
    return true;
}

namespace {
bool build_reference(Renderer& renderer, ecs::World& world, PreviewEntities& out, std::string& error) {
    TestScene scene;
    if (!build_test_scene(renderer, world, scene, error)) return false;
    out.camera = scene.camera;
    out.entities = std::move(scene.entities);
    return true;
}
}  // namespace

JAGE_REGISTER(preview_stages, PreviewStage{"reference", build_reference, test_scene_settings});

}  // namespace jage::renderer

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"play", "--test-scene", "[--test-scene-image <rgba>]", nullptr, {.paths = "test-scene-image", .flags = "test-scene"}});
