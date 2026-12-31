#include "jage/renderer/impostor_scene.hpp"
#include "jage/renderer/hlod_scene.hpp"
// source: own, manual 15 "Quality matrix"
#include <string>

#include "jage/core/hash.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"

// The renderer's scenes of the quality matrix (manual 15, "Quality matrix").
namespace jage::renderer {
namespace {

ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos;
    t->rotation = rot;
    t->scale = scale;
    return e;
}

bool run_test_scene(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) {
    ecs::World w;
    TestScene ts;
    if (!build_test_scene(r, w, ts, error)) return false;
    return visit(w, test_scene_settings());
}

// The test scene under a global volume that tonemaps (ACES) an exposure a stop up: an image whose look needs the grading.
bool run_hdr_scene(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) {
    ecs::World w;
    TestScene ts;
    if (!build_test_scene(r, w, ts, error)) return false;
    link_post_components();
    VolumeProfile p;
    p.name = "quality-hdr";
    p.settings.tonemapping.mode = {TonemappingMode::ACES, true};
    p.settings.color_adjustments.post_exposure = {1.0f, true};
    p.settings.bloom.intensity = {0.5f, true};
    p.settings.bloom.threshold = {1.0f, true};
    p.settings.film_grain.intensity = {0.2f, true};
    const std::uint64_t id = core::fnv1a64("quality-hdr");
    r.volumes().bind_profile(id, p);
    const ecs::TypeId types[] = {ecs::type_id<Volume>()};
    const ecs::Entity e = place(w, {}, {}, {1, 1, 1}, types);
    Volume* vol = w.get<Volume>(e);
    vol->global = true;
    vol->weight = 1;
    vol->profile.id = id;
    w.get<Camera>(ts.camera)->post_processing = true;
    w.advance_tick();
    return visit(w, test_scene_settings());
}

// A closed room 8 x 3 x 8 m under a sun, sixteen lamps inside, no ambient light: the interior case.
bool lamp_room(Renderer& r, const QualitySceneVisit& visit, float range, float intensity, bool shadowed, bool probe, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    ecs::World w;
    const std::uint32_t cube = r.meshes().add_primitive("quality/room-slab", make_cube(1));
    if (cube == 0) { error = "the room's mesh did not upload"; return false; }
    GpuMaterial m;
    m.sampler = r.textures().sampler();
    m.base_color[0] = 0.62f; m.base_color[1] = 0.6f; m.base_color[2] = 0.56f;
    m.smoothness = 0.2f;
    const std::uint32_t material = r.materials().add("quality/room-wall", m, "Lit", false, false);
    std::uint64_t next = 5000;
    const auto slab = [&](const schema::Vec3& pos, const schema::Vec3& size) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(w, pos, {}, size, extra);
        MeshRenderer* mr = w.get<MeshRenderer>(e);
        mr->mesh.id = next++;
        mr->material.id = next++;
        r.bind_mesh(mr->mesh.id, cube);
        r.bind_material(mr->material.id, material);
    };
    if (probe) {
        // a glossy floor that reflects the room through the probe; without one it reflects the clear colour, the sky
        GpuMaterial f = m;
        f.smoothness = 0.9f;
        const std::uint32_t floor = r.materials().add("quality/room-floor", f, "Lit", false, false);
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(w, {0, -0.1f, 0}, {}, {8.4f, 0.2f, 8.4f}, extra);
        MeshRenderer* mr = w.get<MeshRenderer>(e);
        mr->mesh.id = next++;
        mr->material.id = next++;
        r.bind_mesh(mr->mesh.id, cube);
        r.bind_material(mr->material.id, floor);
        // two probes, one per half of the room: a cap of one keeps one, the other half reads it through its own box
        for (const float x : {-2.0f, 2.0f}) {
            const ecs::TypeId probe_types[] = {ecs::type_id<ReflectionProbe>()};
            const ecs::Entity pe = place(w, {x, 1.5f, 0}, {}, {1, 1, 1}, probe_types);
            ReflectionProbe* rp = w.get<ReflectionProbe>(pe);
            rp->type = ReflectionProbeType::Realtime;
            rp->refresh_mode = ReflectionProbeRefreshMode::OnAwake;
            rp->time_slicing = ReflectionProbeTimeSlicing::NoTimeSlicing;
            rp->box_size = {4.5f, 3.6f, 8.6f};  // past each wall by the blend distance: the room's surfaces take the full weight, no sky
            rp->blend_distance = 0.25f;
            rp->resolution = 64;
        }
    } else {
        slab({0, -0.1f, 0}, {8.4f, 0.2f, 8.4f});
    }
    slab({0, 3.1f, 0}, {8.4f, 0.2f, 8.4f});
    slab({-4.1f, 1.5f, 0}, {0.2f, 3.4f, 8.4f});
    slab({4.1f, 1.5f, 0}, {0.2f, 3.4f, 8.4f});
    slab({0, 1.5f, -4.1f}, {8.4f, 3.4f, 0.2f});
    slab({0, 1.5f, 4.1f}, {8.4f, 3.4f, 0.2f});
    const ecs::TypeId light[] = {ecs::type_id<Light>()};
    const ecs::Entity sun = place(w, {0, 20, 0}, quat_from_euler_degrees(-55, 30, 0), {1, 1, 1}, light);
    Light* s = w.get<Light>(sun);
    s->kind = LightKind::Directional; set_reference_intensity(*s, 3); s->color = {1, 0.96f, 0.9f, 1}; s->shadows = true;
    for (int i = 0; i < 16; ++i) {
        const float x = -2.7f + 1.8f * static_cast<float>(i % 4), z = -2.7f + 1.8f * static_cast<float>(i / 4);
        const ecs::Entity e = place(w, {x, 2.0f, z}, {}, {1, 1, 1}, light);
        Light* l = w.get<Light>(e);
        l->kind = LightKind::Point; set_reference_intensity(*l, intensity); l->range = range; l->color = {1, 0.78f, 0.55f, 1}; l->shadows = shadowed;
    }
    const ecs::TypeId env_types[] = {ecs::type_id<Environment>()};
    const ecs::Entity env = w.create(env_types);
    Environment& en = *w.get<Environment>(env);
    en.sun = schema::EntityRef{sun.id()};
    en.ambient_mode = AmbientMode::Flat;
    en.ambient_sky_color = {0.002f, 0.002f, 0.002f, 1};
    const ecs::TypeId cam_types[] = {ecs::type_id<Camera>()};
    const ecs::Entity cam = place(w, {-3.4f, 1.7f, 3.4f}, quat_from_euler_degrees(-12, -45, 0), {1, 1, 1}, cam_types);
    Camera* c = w.get<Camera>(cam);
    c->fov = 75; c->near_plane = 0.05f; c->far_plane = 50; c->msaa = 4;
    c->clear_color = probe ? schema::Color{0.55f, 0.7f, 0.95f, 1} : schema::Color{0, 0, 0, 1};
    w.advance_tick();
    RenderSettings settings = test_scene_settings();
    settings.reflection_probe_blending = probe;
    settings.reflection_probe_box_projection = probe;
    return visit(w, settings);
}
bool run_lamp_room(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) { return lamp_room(r, visit, 2.4f, 1.6f, false, false, error); }
// every lamp reaches every corner: a cluster holds all sixteen, over the low tier's cap of 8
bool run_lamp_room_dense(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) { return lamp_room(r, visit, 12.0f, 0.4f, true, false, error); }
bool run_probe_room(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) { return lamp_room(r, visit, 2.4f, 1.6f, false, true, error); }

// The bakes take the tier's frames and budgets, as a built player's do.
bool run_impostors(Renderer& r, const RenderSettings& tier, const QualitySceneVisit& visit, std::string& error) {
    ecs::World w;
    ImpostorScene is;
    RenderSettings settings = impostor_scene_settings();
    settings.impostor_frames = tier.impostor_frames;
    settings.impostor_frame_size = tier.impostor_frame_size;
    if (!build_impostor_scene(r, w, is, error, settings)) return false;
    return visit(w, settings);
}

bool run_hlod(Renderer& r, const RenderSettings& tier, const QualitySceneVisit& visit, std::string& error) {
    ecs::World w;
    HlodScene hs;
    RenderSettings settings = hlod_scene_settings();
    settings.hlod_triangle_budget = tier.hlod_triangle_budget;
    settings.hlod_cell_size = tier.hlod_cell_size;
    if (!build_hlod_scene(r, w, HlodSceneSpec{}, settings, hs, error)) return false;
    return visit(w, settings);
}

// The decal scene with the Decal feature at Automatic: the decal keys switch it.
bool run_decals(Renderer& r, const RenderSettings&, const QualitySceneVisit& visit, std::string& error) {
    ecs::World w;
    DecalScene ds;
    if (!build_decal_scene(r, w, ds, DecalSettings::Technique::Automatic, error)) return false;
    return visit(w, decal_scene_settings({}));
}

}  // namespace

JAGE_QUALITY_SCENE("decals", "renderer", "the decal scene: projectors and a decal mesh on the test scene's ground, the Decal feature at Automatic", &run_decals, "",
                   R"([{"type": "Decal", "settings": {"technique": "Automatic"}}])");
JAGE_QUALITY_SCENE("test-scene", "renderer", "the renderer's test scene: a row of the shader families, a sun, a lamp and a spot", &run_test_scene);
JAGE_QUALITY_SCENE("hdr-scene", "renderer", "the test scene under a global volume with ACES tonemapping, one stop of exposure, bloom and film grain", &run_hdr_scene);
JAGE_QUALITY_SCENE("lamp-room", "renderer", "a closed room under the sun with sixteen small lamps and no ambient light", &run_lamp_room);
JAGE_QUALITY_SCENE("probe-room", "renderer", "the closed room with a glossy floor and two realtime reflection probes refreshed on awake, one per half, blended, a sky-blue clear colour outside", &run_probe_room,
                   "reflection_probe_blending,reflection_probe_box_projection");
JAGE_QUALITY_SCENE("lamp-room-dense", "renderer", "the closed room with sixteen shadowed lamps of 12 m range, each reaching the whole room", &run_lamp_room_dense);
JAGE_QUALITY_SCENE("impostors", "renderer", "the impostor scene: trees from near to far", &run_impostors);
JAGE_QUALITY_SCENE("hlod", "renderer", "the far-field proxy scene: 20000 props over 4 km", &run_hlod, "shadow_distance");

}  // namespace jage::renderer
