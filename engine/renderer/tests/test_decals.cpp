// Decals (manual chapter 15, "Decals"): the component, the fades, the materials, the scene and the drawing.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "fill_shadow.hpp"

namespace rn = jage::renderer;
namespace p = jage::platform;
namespace json = jage::core::json;

namespace {
float srgb_to_linear(std::uint8_t v) { const float c = static_cast<float>(v) / 255.0f; return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
std::array<float, 3> linear_at(const std::vector<std::uint8_t>& img, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
    return {srgb_to_linear(img[i]), srgb_to_linear(img[i + 1]), srgb_to_linear(img[i + 2])};
}
jage::assets::Image solid(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    jage::assets::Image i;
    i.width = i.height = 4;
    i.format = jage::assets::PixelFormat::RGBA8;
    for (int k = 0; k < 16; ++k) { i.pixels.push_back(r); i.pixels.push_back(g); i.pixels.push_back(b); i.pixels.push_back(a); }
    return i;
}

void clear_features(rn::Renderer& renderer) {
    while (!renderer.features().empty()) {
        const std::string name(renderer.features().front()->name());
        (void)renderer.remove_feature(name);
    }
}
// The device and one renderer per profile for the process of the decalsgpu suite; a case takes a renderer without features and a world of its own.
struct Shared {
    std::unique_ptr<jage::rhi::Device> device;
    std::map<std::string, std::unique_ptr<rn::Renderer>> renderers;
    Shared() {
        device = jage::test::try_create_native_device("decal-tests", true);
        if (device && !jage::jobs::started()) jage::jobs::start();
    }
    // the profile ("" the build's) is already the default one: a renderer starts under it and is used under it
    rn::Renderer& renderer(const std::string& profile) {
        std::unique_ptr<rn::Renderer>& slot = renderers[profile];
        if (!slot) {
            slot = std::make_unique<rn::Renderer>(*device);
            std::string error;
            JAGE_CHECK(slot->init(error));
        }
        clear_features(*slot);
        return *slot;
    }
};
Shared& shared() {
    static Shared s;
    return s;
}
// Metal's shader validation moves a texture's implicit gradient beside a triangle's edge (macOS 27.3): no reference file is compared under it
bool references_compared() {
    std::string on;
    if (!p::get_env("MTL_SHADER_VALIDATION", on) || on != "1") return true;
    std::printf("    no reference file is compared under Metal's shader validation\n");
    return false;
}

// A small rig: an orthographic or perspective camera looking straight down at receivers, decals over them
struct Rig {
    jage::ecs::World world;
    rn::Renderer& renderer;
    std::uint64_t next_id = 100;
    std::map<std::string, jage::assets::Image> images;
    std::uint32_t plane = 0, quad = 0;
    explicit Rig(rn::Renderer& r) : renderer(r) {
        clear_features(renderer);
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        plane = renderer.meshes().add_primitive("rig/plane", rn::make_plane(8, 1));
        jage::assets::MeshPrimitive q;
        for (int k = 0; k < 4; ++k) { const float u = static_cast<float>(k & 1), v = static_cast<float>(k >> 1); q.positions.push_back({u - 0.5f, 0, v - 0.5f}); q.normals.push_back({0, 1, 0}); q.tangents.push_back({1, 0, 0, 1}); q.uv0.push_back({u, v}); q.colors.push_back({1, 1, 1, 1}); }
        q.indices = {0, 2, 1, 1, 2, 3};
        q.bounds_min = {-0.5f, 0, -0.5f}; q.bounds_max = {0.5f, 0, 0.5f};
        quad = renderer.meshes().add_primitive("rig/quad", q);
    }
    rn::MaterialTextureLoader loader() { return [this](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; }; }
    std::uint32_t surface(const std::string& key, const rn::MaterialAsset& a) { std::vector<std::string> issues; const std::uint32_t m = rn::add_material_asset(renderer.materials(), renderer.textures(), key, a, loader(), issues); JAGE_CHECK(issues.empty()); return m; }
    std::uint32_t decal(const std::string& key, const rn::MaterialAsset& a) { std::vector<std::string> issues; const std::uint32_t m = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), key, a, loader(), issues); JAGE_CHECK(issues.empty()); return m; }
    jage::ecs::Entity receiver(const jage::schema::Vec3& pos, const jage::schema::Quat& rot, std::uint32_t mesh, std::uint32_t material, std::uint32_t layers = 1, bool decal_mesh = false, float scale = 1) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = {scale, scale, scale};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = layers; mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
        renderer.bind_mesh(mr->mesh.id, mesh);
        if (decal_mesh) renderer.bind_decal_material(mr->material.id, material); else renderer.bind_material(mr->material.id, material);
        return e;
    }
    jage::ecs::Entity projector(const jage::schema::Vec3& pos, const jage::schema::Quat& rot, std::uint32_t material, const rn::DecalProjector& d, const jage::schema::Vec3& scale = {1, 1, 1}) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = scale;
        *world.get<rn::DecalProjector>(e) = d;
        world.get<rn::DecalProjector>(e)->material.id = next_id++;
        renderer.bind_decal_material(world.get<rn::DecalProjector>(e)->material.id, material);
        return e;
    }
    jage::ecs::Entity camera(bool ortho, const jage::schema::Vec3& pos, float size_or_fov, float near_plane = 0.05f) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->position = pos;
        world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);  // looking down: screen up is -z, right is +x
        rn::Camera* c = world.get<rn::Camera>(e);
        c->orthographic = ortho; c->ortho_size = size_or_fov; c->fov = size_or_fov; c->msaa = 1; c->near_plane = near_plane; c->far_plane = 100;
        c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        return e;
    }
    void sun() {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);  // straight down
        rn::Light* l = world.get<rn::Light>(e);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
    }
    std::vector<std::uint8_t> render(std::uint32_t size = 64) {
        rn::RenderSettings s;
        s.width = s.height = size;
        s.msaa = 1;
        s.shadows = false;
        world.advance_tick();
        std::vector<std::uint8_t> img;
        std::string error;
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        return img;
    }
};
rn::MaterialAsset unlit_white() { rn::MaterialAsset m; m.shader = "Unlit"; m.surface.base_color = {1, 1, 1, 1}; return m; }
rn::MaterialAsset decal_of(const char* texture) { rn::MaterialAsset m; m.shader = "Decal"; m.decal.affects_normal = false; m.textures["Base_Map"] = texture; return m; }
const jage::schema::Quat kDown = rn::quat_from_euler_degrees(-90, 0, 0);  // a projector looking down (JAGE projects along -z)
}  // namespace

// ---- the component, the settings, the fades --------------------------------------------------------

JAGE_TEST(decals, the_projector_component_has_its_defaults_and_registers_with_the_schema) {
    rn::link_renderer_components();
    const rn::DecalProjector d;
    JAGE_CHECK(d.size.x == 1 && d.size.y == 1 && d.size.z == 1 && d.pivot.x == 0 && d.pivot.y == 0 && d.pivot.z == -0.5f);
    JAGE_CHECK(d.uv_scale.x == 1 && d.uv_scale.y == 1 && d.uv_bias.x == 0 && d.uv_bias.y == 0 && d.draw_distance == 1000 && d.start_fade == 0.9f);
    JAGE_CHECK(d.start_angle_fade == 180 && d.end_angle_fade == 180 && d.opacity == 1 && d.scale_mode == rn::DecalScaleMode::ScaleInvariant && d.rendering_layers == 1);
    const jage::schema::Type* t = jage::schema::find_type("DecalProjector");
    JAGE_CHECK(t != nullptr && t->is_component);
    rn::DecalProjector p;
    p.size = {2, 3, 4}; p.scale_mode = rn::DecalScaleMode::InheritFromHierarchy; p.rendering_layers = 6;
    p.start_angle_fade = 17.25f; p.end_angle_fade = 123.5f;
    const json::Value v = rn::decal_projector_to_json(p);
    JAGE_CHECK(v.find("scale_mode") != nullptr && v.find("scale_mode")->as_string() == "InheritFromHierarchy");
    JAGE_CHECK(v.find("start_angle_fade") && v.find("start_angle_fade")->as_double() == 17.25);
    JAGE_CHECK(v.find("end_angle_fade") && v.find("end_angle_fade")->as_double() == 123.5);
    rn::DecalProjector back;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(jage::schema::from_json(*t, v, &back, issues) && back.size.y == 3 && back.rendering_layers == 6 && back.scale_mode == rn::DecalScaleMode::InheritFromHierarchy);
    JAGE_CHECK(back.start_angle_fade == p.start_angle_fade && back.end_angle_fade == p.end_angle_fade);
}

JAGE_TEST(decals, feature_settings_read_names_and_values_and_pick_the_technique_by_profile) {
    rn::DecalSettings s;
    std::string error;
    json::Value v;
    json::ParseError perr;
    JAGE_CHECK(json::parse(R"({"technique":"ScreenSpace","maxDrawDistance":250,"decalLayers":true,"surfaceData":"AlbedoNormal","normalBlend":"High"})", v, perr));
    JAGE_CHECK(rn::decal_settings_from_json(v, s, error) && s.technique == rn::DecalSettings::Technique::ScreenSpace && s.max_draw_distance == 250 && s.decal_layers && s.surface_data == rn::DecalSettings::SurfaceData::AlbedoNormal && s.normal_blend == rn::DecalSettings::NormalBlend::High);
    JAGE_CHECK(json::parse(R"({"technique":1,"surfaceData":0,"normalBlend":1,"decalLayers":0})", v, perr) && rn::decal_settings_from_json(v, s, error) && s.technique == rn::DecalSettings::Technique::DBuffer && s.surface_data == rn::DecalSettings::SurfaceData::Albedo && !s.decal_layers);
    JAGE_CHECK(json::parse(R"({"technique":"Deferred"})", v, perr) && !rn::decal_settings_from_json(v, s, error) && error == "technique");
    JAGE_CHECK(json::parse(R"({"blend":true})", v, perr) && !rn::decal_settings_from_json(v, s, error) && error.find("unknown setting blend") != std::string::npos);
    rn::DecalSettings back;
    JAGE_CHECK(rn::decal_settings_from_json(rn::decal_settings_to_json(s), back, error) && back.technique == s.technique && back.surface_data == s.surface_data);
    // Automatic: DBuffer on the desktop, Screen Space in the low profile
    rn::DecalSettings automatic;
    JAGE_CHECK(rn::decal_technique(automatic, false) == rn::DecalTechnique::DBuffer && rn::decal_technique(automatic, true) == rn::DecalTechnique::ScreenSpace);
    automatic.technique = rn::DecalSettings::Technique::DBuffer;
    JAGE_CHECK(rn::decal_technique(automatic, true) == rn::DecalTechnique::DBuffer);
    // the feature: DBuffer after the prepasses with the depth-normals prepass, Screen Space after the opaques
    rn::DecalSettings dbuffer, screen;
    dbuffer.technique = rn::DecalSettings::Technique::DBuffer;
    screen.technique = rn::DecalSettings::Technique::ScreenSpace;
    const rn::DecalFeature fd(dbuffer), fs(screen);
    JAGE_CHECK(fd.event() == rn::RenderPassEvent::AfterRenderingPrePasses && fd.requires_depth_normals() && !fd.writes_camera_color());
    JAGE_CHECK(fs.event() == rn::RenderPassEvent::AfterRenderingOpaques && !fs.requires_depth_normals() && fs.writes_camera_color());
    screen.decal_layers = true;
    JAGE_CHECK(rn::DecalFeature(screen).requires_depth_normals());  // The prepass supplies rendering layers.
    // project.json: feature type "Decal"
    JAGE_CHECK(json::parse(R"({"type":"Decal","settings":{"technique":"DBuffer"}})", v, perr));
    std::unique_ptr<rn::RendererFeature> f = rn::make_feature(v, "", error);
    JAGE_CHECK(f != nullptr && f->name() == "Decal");
    JAGE_CHECK(json::parse(R"({"type":"Decal","settings":{"technique":"Sideways"}})", v, perr) && rn::make_feature(v, "", error) == nullptr && error.find("Decal: bad technique") != std::string::npos);
}

JAGE_TEST(decals, distance_fades_linearly_to_the_capped_draw_distance) {
    rn::DecalProjector d;
    d.draw_distance = 20; d.start_fade = 0.5f; d.size = {4, 4, 2};
    const float radius = rn::decal_box(d, rn::Mat4{}).radius;
    JAGE_CHECK(std::fabs(radius - 3) < 1e-5f);
    const float rows[][2] = {{8, 1}, {10, 1}, {12.5f, 0.75f}, {15, 0.5f}, {17.5f, 0.25f}, {20, 0}, {21, 0}};
    for (const auto& [distance, fade] : rows) JAGE_CHECK(rn::decal_distance_fade(d, radius, distance) == fade);
    JAGE_CHECK(rn::decal_distance_fade(d, radius, 9, 12) == 0.5f);
    JAGE_CHECK(rn::decal_distance_fade(d, radius, 0, 0) == 0);
    d.start_fade = 1;
    JAGE_CHECK(rn::decal_distance_fade(d, radius, 11.9f, 12) == 1 && rn::decal_distance_fade(d, radius, 12, 12) == 0);
    d.start_fade = 0;
    JAGE_CHECK(rn::decal_distance_fade(d, radius, 5) == 0.75f);
}

namespace {
// The cubic at quarters of the interval from 15 to 75 degrees, with a sample on either side.
constexpr float kAngleSamples[][2] = {{0, 1}, {15, 1}, {30, 27.0f / 32}, {45, 0.5f}, {60, 5.0f / 32}, {75, 0}, {80, 0}};
float at_angle(float degrees) {
    return rn::decal_angle_fade_factor(rn::decal_angle_fade(15, 75), std::cos(degrees * (std::numbers::pi_v<float> / 180.0f)));
}
}  // namespace

JAGE_TEST(decals, angle_fades_by_smoothstep_in_degrees) {
    for (const auto& [degrees, expected] : kAngleSamples) JAGE_CHECK(std::fabs(at_angle(degrees) - expected) < 1e-5f);
    const auto full = rn::decal_angle_fade(-10, 190);
    JAGE_CHECK(std::fabs(rn::decal_angle_fade_factor(full, 1.00001f) - 1) < 1e-6f && rn::decal_angle_fade_factor(full, -1.00001f) < 1e-6f);
    JAGE_CHECK(std::fabs(rn::decal_angle_fade_factor(full, -0.5f) - 7.0f / 27) < 1e-5f);
    const auto narrow = rn::decal_angle_fade(0, std::numeric_limits<float>::min());
    JAGE_CHECK(rn::decal_angle_fade_factor(narrow, 1) == 1 && rn::decal_angle_fade_factor(narrow, 0) == 0);
    for (const float end : {20.0f, 60.0f}) JAGE_CHECK(rn::decal_angle_fade_factor(rn::decal_angle_fade(60, end), -1) == 1);
}

JAGE_TEST(decals, the_box_follows_the_pivot_size_and_scale_mode) {
    // the default box: from the entity forward (-z) by the projection depth
    rn::DecalProjector d;
    const rn::DecalBox b = rn::decal_box(d, rn::Mat4::translation(1, 2, 3));
    JAGE_CHECK(std::fabs(b.centre.x - 1) < 1e-6f && std::fabs(b.centre.y - 2) < 1e-6f && std::fabs(b.centre.z - 2.5f) < 1e-6f);
    const jage::schema::Vec3 near = b.world_to_box.transform_point({1, 2, 3}), far = b.world_to_box.transform_point({1, 2, 2});
    JAGE_CHECK(std::fabs(near.z - 0.5f) < 1e-6f && std::fabs(far.z + 0.5f) < 1e-6f);
    // under a transform scaled (2, 1, 1) Scale Invariant covers one metre, Inherit from Hierarchy two
    const rn::Mat4 scaled = rn::Mat4::scale(2, 1, 1);
    for (const auto& [mode, half] : {std::pair{rn::DecalScaleMode::ScaleInvariant, 0.5f}, std::pair{rn::DecalScaleMode::InheritFromHierarchy, 1.0f}}) {
        rn::DecalProjector m;
        m.scale_mode = mode;
        const rn::DecalBox box = rn::decal_box(m, scaled);
        for (const float x : {0.25f, 0.45f, 0.55f, 0.9f, 1.1f}) JAGE_CHECK((std::fabs(box.world_to_box.transform_point({x, 0, -0.5f}).x) <= 0.5f) == (x < half));
    }
}

JAGE_TEST(decals, the_draw_order_is_priority_then_material_then_entity) {
    const rn::DecalSortKey keys[] = {{1, "b", 5}, {0, "z", 9}, {0, "a", 7}, {1, "a", 3}, {0, "a", 2}};
    const std::vector<std::uint32_t> order = rn::decal_draw_order(keys);
    const std::vector<std::uint32_t> expect = {4, 2, 1, 3, 0};
    JAGE_CHECK(order == expect);
}

JAGE_TEST(decals, decal_materials_round_trip) {
    rn::link_material_types();
    const jage::schema::Type* t = jage::schema::find_type("UrpDecalMaterial");
    JAGE_CHECK(t != nullptr);
    for (const char* f : {"Normal_Blend", "_DrawOrder", "_DecalMeshBiasType", "_DecalMeshDepthBias", "_DecalMeshViewBias", "affectsAlbedo", "affectsNormal", "affectsNormalBlend", "affectsMAOS", "affectsEmission", "angleFade"}) {
        bool found = false;
        for (const jage::schema::Field& field : t->fields) if (field.name == f) found = true;
        JAGE_CHECK(found);
    }
    rn::MaterialAsset a;
    a.shader = "Decal";
    JAGE_CHECK(a.family() == rn::MaterialFamily::Decal && a.schema_type() == "UrpDecalMaterial" && !a.transparent());
    a.decal.draw_order = 3; a.decal.affects_maos = true; a.decal.mesh_bias_type = rn::DecalMeshBiasType::ViewBias;
    a.textures["Base_Map"] = "textures/crack.png";
    rn::MaterialAsset back;
    std::string error;
    JAGE_CHECK(back.from_json(a.to_json(), error) && back.shader == "Decal" && back.decal.draw_order == 3 && back.decal.affects_maos && back.decal.mesh_bias_type == rn::DecalMeshBiasType::ViewBias && back.textures["Base_Map"] == "textures/crack.png");
    // the record's defaults: albedo, normal with blend
    const rn::GpuDecalMaterial def = rn::decal_material_record(rn::DecalMaterialProperties{});
    JAGE_CHECK(def.flags == (rn::kDecalAlbedo | rn::kDecalNormal | rn::kDecalNormalBlend) && def.normal_blend == 0.5f);
    JAGE_CHECK((rn::decal_material_record(back.decal).flags & (rn::kDecalMAOS | rn::kDecalViewBias)) == (rn::kDecalMAOS | rn::kDecalViewBias));
    // a decal material does not go to the surface store
    std::vector<std::string> issues;
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    if (dev) {
        rn::MaterialStore materials(*dev);
        rn::TextureStore textures(*dev);
        JAGE_CHECK(rn::add_material_asset(materials, textures, "decal", a, {}, issues) == 0xFFFFFFFFu && issues.size() == 1);
    }
}

JAGE_TEST(decalscli, render_the_decal_scene) {
    // the decal scene through the CLI: Screen Space asked for, two frames byte-identical (needs a GPU)
    if (!jage::test::require_native_backend("decal rendering")) return;
    p::ProcessResult res;
    const jage::test::TempDir png_tmp("decal-cli-scene");
    const std::string png = png_tmp.child("file.png");
    const std::string_view render[] = {"render", "decals", "--technique", "screen-space", "--frames", "2", "--out", png};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, res) && p::exists(png));
    JAGE_CHECK(res.stdout_text.find("frame 2: 0 bytes differ") != std::string::npos && res.stdout_text.find("decals 11, decal meshes 1") != std::string::npos);
    JAGE_CHECK(res.stdout_text.find(", screen space") != std::string::npos);
    (void)p::remove_file(png);
}

// ---- on a native device ----------------------------------------------------------------------------

namespace {
// A source whose draws read the camera depth whatever the pipeline asks, as the particles' soft built-in sprites do.
struct SoftSprites final : rn::ProceduralSource {
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>&) override {}
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
    [[nodiscard]] bool wants_scene_depth() const noexcept override { return true; }
};
}  // namespace

// The low tier's forms on the default shader profile: Automatic draws Screen Space and the soft sprites make no depth copy.
JAGE_TEST(decalsgpu, the_low_forms_take_screen_space_decals_and_no_soft_sprite_copy_on_the_default_profile) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    if (jage::shaders::profile_rules(jage::shaders::default_profile()).low_variant) { std::printf("    the process runs the low profile: skipped\n"); return; }
    rn::Renderer& renderer = sh.renderer({});
    std::string error;
    jage::ecs::World world;
    rn::DecalScene ds;
    JAGE_CHECK(rn::build_decal_scene(renderer, world, ds, rn::DecalSettings::Technique::Automatic, error));
    SoftSprites sprites;
    renderer.add_procedural_source(&sprites);
    rn::RenderSettings settings = rn::decal_scene_settings({});
    std::vector<std::uint8_t> img;
    for (const bool asked : {false, true}) {
        settings.low_forms = asked;
        // a renderer of the low profile (the GL classes) takes the low forms in both frames
        const bool low = asked || renderer.low_profile();
        // the low frame's Lit pipelines are keys its own census lists: nothing reported as unlisted
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
        const rn::RenderStats st = renderer.stats();
        JAGE_CHECK(st.dbuffer == !low && st.decal_screen_space == low && st.depth_texture == !low);
        // the feature moves to the event its technique now answers
        const auto features = renderer.features();
        for (std::size_t i = 1; i < features.size(); ++i)
            JAGE_CHECK(static_cast<int>(features[i - 1]->event()) + features[i - 1]->event_offset() <= static_cast<int>(features[i]->event()) + features[i]->event_offset());
    }
    renderer.remove_procedural_source(&sprites);
}

JAGE_TEST(decalsgpu, the_decal_scene_matches_its_references_per_technique_and_profile) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    const std::string before = jage::shaders::default_profile();
    for (const std::string& profile : {std::string(), std::string("low")})
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        if (!profile.empty() && !rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); continue; }
        jage::shaders::set_default_profile(profile.empty() ? before : profile);
        rn::Renderer& renderer = sh.renderer(profile);
        std::string error;
        jage::ecs::World world;
        rn::DecalScene ds;
        JAGE_CHECK(rn::build_decal_scene(renderer, world, ds, technique, error));
        rn::RenderSettings settings = rn::decal_scene_settings(profile);
        settings.sun_visibility = false;
        std::vector<std::uint8_t> first, second, ref, searched;
        JAGE_CHECK(renderer.render_to_image(world, settings, searched, error));
        settings.sun_visibility = true;
        jage::core::reset();
        JAGE_CHECK(renderer.render_to_image(world, settings, first, error));
        const rn::RenderStats st = renderer.stats();
        const bool dbuffer = technique == rn::DecalSettings::Technique::DBuffer;
        JAGE_CHECK(rn::fill_test::shadow_difference(dbuffer ? "DBuffer search / pass" : "screen search / pass", settings.width, searched, first) <= 4);
        JAGE_CHECK(st.decals == 11 && st.decal_meshes == 1 && st.dbuffer == dbuffer && st.decal_screen_space == !dbuffer && st.decal_draws > 0);
        // the profiler sees the decal work: the frame's preparation and the technique's pass
        bool prepared = false, pass = false;
        for (const auto profile_snapshot = jage::core::capture(); const auto& z : profile_snapshot.zones) {
            prepared = prepared || z.name == "decals-prepare";
            pass = pass || z.name == (dbuffer ? "decal-dbuffer" : "decal-screen-space");
        }
        JAGE_CHECK(prepared && pass);
        JAGE_CHECK(renderer.render_to_image(world, settings, second, error) && first == second);  // deterministic
        const std::string path = std::string(JAGE_RENDERER_REFS) + "/" + rn::decal_scene_reference_name(dbuffer ? rn::DecalTechnique::DBuffer : rn::DecalTechnique::ScreenSpace, sh.device->capabilities().backend, profile);
        if (references_compared() && jage::test::load_reference(path, first, ref, rn::owns_reference(sh.device->capabilities().backend))) {
            const std::size_t diff = jage::rhi::compare_reference(first, ref, 4);
            if (diff != 0) { std::printf("    %s: %zu bytes beyond four levels\n", path.c_str(), diff); jage::test::keep_actual(path, first); }
            JAGE_CHECK(diff == 0);
        }
    }
    jage::shaders::set_default_profile(before);
}

JAGE_TEST(decalsgpu, a_camera_that_leaves_the_decals_out_draws_the_surface_bare) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        Rig rig(sh.renderer(""));
        rn::DecalSettings s;
        s.technique = technique;
        rig.renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("effects/floor", lit));
        rig.sun();
        const jage::ecs::Entity camera = rig.camera(true, {0, 5, 0}, 1);
        const std::vector<std::uint8_t> bare = rig.render();
        rig.images["effects/white"] = solid(255, 40, 40, 255);
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("effects/decal", decal_of("effects/white")), rn::DecalProjector{});
        const std::vector<std::uint8_t> with = rig.render();
        JAGE_CHECK(with != bare && rig.renderer.stats().decals == 1);
        rig.world.get<rn::Camera>(camera)->effects.decals = false;
        const std::vector<std::uint8_t> without = rig.render();
        JAGE_CHECK(without == bare && rig.renderer.stats().decals == 0);
    }
}

JAGE_TEST(decalsgpu, the_feature_without_decals_leaves_the_test_scene_byte_identical) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // the test scene without the feature: within four levels of its reference (renderer.scene's rule)
    auto render = [&](const rn::DecalSettings::Technique* technique, std::vector<std::uint8_t>& img) {
        rn::Renderer& renderer = sh.renderer("");
        std::string error;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error));
        if (technique != nullptr) {
            rn::DecalSettings s;
            s.technique = *technique;
            renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        }
        JAGE_CHECK(renderer.render_to_image(world, rn::test_scene_settings(), img, error));
        JAGE_CHECK(!renderer.stats().dbuffer && !renderer.stats().decal_screen_space && renderer.stats().decals == 0);
    };
    std::vector<std::uint8_t> plain, ref;
    render(nullptr, plain);
    if (references_compared()) {
        JAGE_CHECK(jage::test::read_reference(std::string(JAGE_RENDERER_REFS) + "/test-scene" + std::string(jage::rhi::reference_suffix(sh.device->capabilities().backend)) + ".rgba", ref));
        JAGE_CHECK(jage::rhi::compare_reference(plain, ref, 4) == 0);
    }
    // with the feature and no decal, through either technique: byte-identical to the render without it
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        std::vector<std::uint8_t> img;
        render(&technique, img);
        if (img != plain) {
            std::size_t differ = 0;
            for (std::size_t b = 0; b < std::min(img.size(), plain.size()); ++b) if (img[b] != plain[b]) ++differ;
            std::printf("    technique %d: %zu bytes differ from the render without the feature\n", static_cast<int>(technique), differ);
        }
        JAGE_CHECK(img == plain);
    }
}

// Bug: both scene builders named a texture "checker", so the second scene drawn on one renderer took the first one's image.
JAGE_TEST(decalsgpu, the_urp_and_decal_scenes_draw_on_a_used_renderer_as_on_a_fresh_one) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    auto urp_frame = [](rn::Renderer& renderer) {
        std::string error;
        jage::ecs::World world;
        rn::UrpShaderScene scene;
        JAGE_CHECK(rn::build_urp_shader_scene(renderer, world, scene, error));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, rn::urp_shader_scene_settings(), img, error));
        return img;
    };
    auto decal_frame = [](rn::Renderer& renderer) {
        std::string error;
        jage::ecs::World world;
        rn::DecalScene scene;
        JAGE_CHECK(rn::build_decal_scene(renderer, world, scene, rn::DecalSettings::Technique::DBuffer, error));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, rn::decal_scene_settings(""), img, error));
        return img;
    };
    auto fresh = [&sh](auto&& frame) {
        rn::Renderer renderer(*sh.device);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        return frame(renderer);
    };
    const std::vector<std::uint8_t> urp_alone = fresh(urp_frame), decal_alone = fresh(decal_frame);
    JAGE_CHECK(urp_alone != decal_alone);
    // the decal scene first, the material layers scene second on the same renderer, then the other way round
    std::vector<std::uint8_t> urp_second, decal_second;
    fresh([&](rn::Renderer& renderer) { (void)decal_frame(renderer); clear_features(renderer); urp_second = urp_frame(renderer); return 0; });
    fresh([&](rn::Renderer& renderer) { (void)urp_frame(renderer); decal_second = decal_frame(renderer); return 0; });
    JAGE_CHECK(urp_second == urp_alone);
    JAGE_CHECK(decal_second == decal_alone);
}

JAGE_TEST(decalsgpu, projection_uv_box_opacity_order_and_layers_per_pixel) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        const bool dbuffer = technique == rn::DecalSettings::Technique::DBuffer;
        auto setup = [&](rn::Renderer& renderer, bool layers) { rn::DecalSettings s; s.technique = technique; s.decal_layers = layers; renderer.add_feature(std::make_unique<rn::DecalFeature>(s)); };
        // UV quadrants: bottom left red, bottom right green, top left blue, top right white.
        {
            rn::Renderer& renderer = sh.renderer("");
            Rig rig(renderer);
            jage::assets::Image q;
            q.width = q.height = 8;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                // The image's first rows are at the top of the box (v up).
                const bool top = y < 4, right = x >= 4;
                const std::uint8_t c[4] = {static_cast<std::uint8_t>((!top && !right) || (top && right) ? 255 : 0), static_cast<std::uint8_t>((!top && right) || (top && right) ? 255 : 0), static_cast<std::uint8_t>(top ? 255 : 0), 255};
                q.pixels.insert(q.pixels.end(), c, c + 4);
            }
            rig.images["quadrants"] = q;
            const std::uint32_t m = rig.surface("unlit", unlit_white());
            (void)rig.receiver({0, 0, 0}, {}, rig.plane, m);
            rn::DecalProjector d;
            (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("quadrants", decal_of("quadrants")), d);
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            setup(renderer, false);
            const std::vector<std::uint8_t> img = rig.render();
            const auto bl = linear_at(img, 64, 20, 44), br = linear_at(img, 64, 44, 44), tl = linear_at(img, 64, 20, 20), tr = linear_at(img, 64, 44, 20);
            if (dbuffer) {
                JAGE_CHECK(bl[0] > 0.98f && bl[1] < 0.02f && bl[2] < 0.02f);
                JAGE_CHECK(br[0] < 0.02f && br[1] > 0.98f && br[2] < 0.02f);
                JAGE_CHECK(tl[0] < 0.02f && tl[1] < 0.02f && tl[2] > 0.98f);
                JAGE_CHECK(tr[0] > 0.98f && tr[1] > 0.98f && tr[2] > 0.98f);
            } else {
                // Screen Space lights the decal: the dominant channel still names the quadrant
                JAGE_CHECK(bl[0] > bl[1] * 4 && br[1] > br[0] * 4 && tl[2] > tl[0] * 4 && tr[0] > 0.1f && tr[1] > 0.1f && tr[2] > 0.1f);
            }
            JAGE_CHECK(linear_at(img, 64, 4, 32)[1] > 0.98f);  // outside the 1 m box (half the 2 m view): the white receiver
        }
        // the box along the projection: from the projector (y 0.5) one metre down (receivers at 0.45 and -0.45 covered, 0.55 and -0.55 not)
        for (const float h : {0.45f, 0.55f, -0.45f, -0.55f}) {
            rn::Renderer& renderer = sh.renderer("");
            Rig rig(renderer);
            rig.images["red"] = solid(255, 0, 0, 255);
            const std::uint32_t m = rig.surface("unlit", unlit_white());
            (void)rig.receiver({0, h, 0}, {}, rig.plane, m);
            (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            setup(renderer, false);
            const std::vector<std::uint8_t> img = rig.render();
            const bool covered = linear_at(img, 64, 32, 32)[1] < 0.5f;
            JAGE_CHECK(covered == (std::fabs(h) < 0.5f));
        }
        // Opacity times base alpha.
        if (dbuffer) {
            rn::Renderer& renderer = sh.renderer("");
            Rig rig(renderer);
            rig.images["red-half"] = solid(255, 0, 0, 128);
            const std::uint32_t m = rig.surface("unlit", unlit_white());
            (void)rig.receiver({0, 0, 0}, {}, rig.plane, m);
            rn::DecalProjector d;
            d.opacity = 0.5f;
            (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red-half", decal_of("red-half")), d);
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            setup(renderer, false);
            const std::vector<std::uint8_t> img = rig.render();
            const float a = 0.5f * 128.0f / 255.0f;
            JAGE_CHECK(std::fabs(linear_at(img, 64, 32, 32)[1] - (1 - a)) < 0.01f && linear_at(img, 64, 32, 32)[0] > 0.98f);
        }
        // Red (1) draws over blue (0). A receiver on another layer stays bare with decal layers on.
        for (const bool layers : {false, true}) {
            rn::Renderer& renderer = sh.renderer("");
            Rig rig(renderer);
            rig.images["red"] = solid(255, 0, 0, 255);
            rig.images["blue"] = solid(0, 0, 255, 255);
            const std::uint32_t m = rig.surface("unlit", unlit_white());
            (void)rig.receiver({0, 0, -0.5f}, {}, rig.plane, m, 1, false, 0.125f);
            (void)rig.receiver({0, 0, 0.5f}, {}, rig.plane, m, 2, false, 0.125f);  // the lower half of the view, on layer 2
            rn::MaterialAsset red = decal_of("red");
            red.decal.draw_order = 1;
            const std::uint32_t mred = rig.decal("a-red", red), mblue = rig.decal("b-blue", decal_of("blue"));
            rn::DecalProjector d;
            d.size = {2, 2, 1};
            (void)rig.projector({0.25f, 0.5f, 0}, kDown, mred, d);  // created first
            (void)rig.projector({-0.25f, 0.5f, 0}, kDown, mblue, d);
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            setup(renderer, layers);
            const std::vector<std::uint8_t> img = rig.render();
            const auto overlap_top = linear_at(img, 64, 32, 16), overlap_bottom = linear_at(img, 64, 32, 48);
            JAGE_CHECK(overlap_top[0] > overlap_top[2] * 4);  // red on top
            if (layers) JAGE_CHECK(overlap_bottom[0] > 0.9f && overlap_bottom[1] > 0.9f && overlap_bottom[2] > 0.9f);  // the layer-2 receiver keeps its white
            else JAGE_CHECK(overlap_bottom[0] > overlap_bottom[2] * 4 && overlap_bottom[1] < 0.5f);
        }
    }
}

JAGE_TEST(decalsgpu, projector_coverage_matches_linear_distance_and_smooth_angle) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // the distance fade: a perspective camera at x above the box centre, draw distance 6, start fade 0.5, a 1 m box
    const float distances[][2] = {{3, 1}, {4.5f, 0.5f}, {5.25f, 0.25f}, {6, 0}};
    for (const auto& [x, fade] : distances) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        const std::uint32_t m = rig.surface("unlit", unlit_white());
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, m);
        rn::DecalProjector d;
        d.pivot = {0, 0, 0};
        d.draw_distance = 6; d.start_fade = 0.5f;
        (void)rig.projector({0, 0, 0}, kDown, rig.decal("red", decal_of("red")), d);
        rig.camera(false, {0, x, 0}, 20);
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        const float coverage = 1 - linear_at(img, 64, 32, 32)[1];
        std::printf("    distance %.2f m: coverage %.5f, expected %.5f\n", static_cast<double>(x), static_cast<double>(coverage), static_cast<double>(fade));
        JAGE_CHECK(std::fabs(coverage - fade) < 0.01f);
        JAGE_CHECK(renderer.stats().decals == (fade > 0 ? 1u : 0u));
    }
    auto angle_coverage = [&](float theta, bool enabled) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        const std::uint32_t m = rig.surface("unlit", unlit_white());
        (void)rig.receiver({0, 0, 0}, rn::quat_from_euler_degrees(theta, 0, 0), rig.plane, m);
        rn::MaterialAsset fading = decal_of("red");
        fading.decal.angle_fade = enabled;
        rn::DecalProjector d;
        d.size = {2, 2, 3}; d.pivot = {0, 0, -1.5f};
        d.start_angle_fade = 15; d.end_angle_fade = 75;
        (void)rig.projector({0, 1.5f, 0}, kDown, rig.decal(enabled ? "red-fading" : "red-fixed", fading), d);
        rig.camera(true, {0, 5, 0}, 0.25f);
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        return 1 - linear_at(rig.render(), 64, 32, 32)[1];
    };
    for (const auto& [theta, expected] : kAngleSamples) {
        const float coverage = angle_coverage(theta, true), cpu = at_angle(theta);
        std::printf("    angle %.1f deg: coverage %.5f, CPU %.5f, expected %.5f\n", static_cast<double>(theta), static_cast<double>(coverage), static_cast<double>(cpu), static_cast<double>(expected));
        JAGE_CHECK(std::fabs(coverage - expected) < 0.015f && std::fabs(coverage - cpu) < 0.015f);
    }
    JAGE_CHECK(angle_coverage(80, false) > 0.99f);
}

JAGE_TEST(decalsgpu, which_surfaces_take_the_decal_buffers) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // Opaque lit and unlit shaders take the DBuffer. Particles and transparent surfaces do not.
    struct Case { const char* shader; bool transparent; bool takes; };
    const Case cases[] = {{"Lit", false, true}, {"ComplexLit", false, true}, {"SimpleLit", false, true}, {"BakedLit", false, true}, {"Unlit", false, true}, {"Toon", false, true}, {"ParticlesLit", false, false}, {"ParticlesUnlit", false, false}, {"Lit", true, false}};
    for (const Case& c : cases) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        rn::MaterialAsset m;
        m.shader = c.shader;
        if (m.family() == rn::MaterialFamily::Particles) { m.particle.base_color = {1, 1, 1, 1}; }
        else { m.surface.base_color = {1, 1, 1, c.transparent ? 0.99f : 1.0f}; if (c.transparent) m.surface.surface = rn::SurfaceType::Transparent; }
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface(std::string("receiver-") + c.shader, m));
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        const auto px = linear_at(img, 64, 32, 32);
        const bool red = px[0] > px[1] * 3 && px[0] > 0.02f;
        if (red != c.takes) std::printf("    %s%s: %f %f %f\n", c.shader, c.transparent ? " (transparent)" : "", static_cast<double>(px[0]), static_cast<double>(px[1]), static_cast<double>(px[2]));
        JAGE_CHECK(red == c.takes);
    }
    // Terrain Lit: the material layers scene's terrain under a decal changes where the decal is and nowhere else
    {
        rn::Renderer& renderer = sh.renderer("");
        std::string error;
        jage::ecs::World world;
        rn::UrpShaderScene us;
        JAGE_CHECK(rn::build_urp_shader_scene(renderer, world, us, error));
        const rn::RenderSettings settings = rn::urp_shader_scene_settings();
        std::vector<std::uint8_t> before, after;
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        JAGE_CHECK(renderer.render_to_image(world, settings, before, error));
        std::vector<std::string> issues;
        rn::MaterialAsset red;
        red.shader = "Decal";
        const std::uint32_t md = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "terrain-decal", red, {}, issues);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::DecalProjector>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = {4.0f, 2.0f, -9.0f}; t->rotation = kDown;  // over the terrain patch behind the scene
        rn::DecalProjector* d = world.get<rn::DecalProjector>(e);
        d->size = {6, 4, 5};
        d->material.id = 777;
        renderer.bind_decal_material(777, md);
        world.advance_tick();
        // every draw of the DBuffer frame is made: on texture slots Terrain Lit's reads fit its units
        const std::uint64_t errors = jage::core::errors_emitted();
        JAGE_CHECK(renderer.render_to_image(world, settings, after, error) && renderer.stats().dbuffer);
        JAGE_CHECK(jage::core::errors_emitted() == errors);
        std::size_t changed = 0;
        for (std::size_t i = 0; i < before.size(); ++i) if (before[i] != after[i]) ++changed;
        JAGE_CHECK(changed > 100);
    }
}

// Bug: a decal under lying snow kept its paint on the snow. Under closed snow it is gone in both techniques, and one that refuses the snow shows
JAGE_TEST(decalsgpu, lying_snow_covers_a_decal_and_leaves_one_that_refuses_it) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        for (const bool takes : {true, false}) {
            rn::Renderer& renderer = sh.renderer("");
            Rig rig(renderer);
            rig.images["red"] = solid(255, 0, 0, 255);
            (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("unlit", unlit_white()));
            rn::MaterialAsset paint = decal_of("red");
            paint.lying_snow = takes;
            (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal(takes ? "red" : "red-over-snow", paint), rn::DecalProjector{});
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            rn::DecalSettings s;
            s.technique = technique;
            renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
            float green[2];
            for (int k = 0; k < 2; ++k) {
                rn::FrameOverride::LyingSnow& snow = renderer.frame_override().snow;
                snow.amount = static_cast<float>(k); snow.height = -10; snow.band = 1; snow.steepest = 0.6f; snow.whole = 0.7f;
                green[k] = linear_at(rig.render(), 64, 32, 32)[1];
            }
            renderer.frame_override().snow = {};
            std::printf("    %s decal that %s the snow: green %.3f bare, %.3f under it\n", technique == rn::DecalSettings::Technique::DBuffer ? "DBuffer" : "screen space", takes ? "takes" : "refuses", static_cast<double>(green[0]), static_cast<double>(green[1]));
            JAGE_CHECK(green[0] < 0.05f && (takes ? green[1] > 0.9f : green[1] < 0.05f));
        }
    }
}

// Bug: on texture slots a layer sampler twin of a Terrain Lit with normal and mask arrays took a sixth array unit beside the decal buffers.
JAGE_TEST(decalsgpu, a_terrain_layer_with_its_own_sampler_stays_within_the_array_units_under_dbuffer) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    rn::Renderer& renderer = sh.renderer("");
    Rig rig(renderer);
    for (int i = 0; i < 2; ++i) {
        rig.images["tw-l" + std::to_string(i)] = solid(i == 0 ? 200 : 40, 120, 60, 255);
        rig.images["tw-n" + std::to_string(i)] = solid(128, 128, 255, 255);
        rig.images["tw-m" + std::to_string(i)] = solid(0, 255, 128, 255);
    }
    rig.images["tw-control"] = solid(128, 127, 0, 0);
    rig.images["red"] = solid(255, 0, 0, 255);
    rn::MaterialAsset t;
    t.shader = "TerrainLit";
    t.terrain.terrain_size = {8, 8};
    for (int i = 0; i < 2; ++i) {
        rn::TerrainLayerProperties l; l.tile_size = {1, 1}; t.terrain.layers.push_back(l);
        t.textures["_Splat" + std::to_string(i)] = "tw-l" + std::to_string(i);
        t.textures["_Normal" + std::to_string(i)] = "tw-n" + std::to_string(i);
        t.textures["_Mask" + std::to_string(i)] = "tw-m" + std::to_string(i);
    }
    t.textures["_Control"] = "tw-control";
    const rn::MaterialTextureImportLoader point = [](const std::string& ref, rn::MaterialTextureImport& imp) {
        if (ref != "tw-l1") return false;
        imp.sampler.filter = jage::assets::TextureFilter::Point;
        return true;
    };
    struct Warnings { std::mutex mutex; std::vector<std::string> lines; } warnings;
    const auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.subsystem != "renderer" || d.severity != jage::core::Severity::Warning || d.message.find("no unit for a second sampler") == std::string::npos) return;
        Warnings& w = *static_cast<Warnings*>(user);
        const std::lock_guard lock(w.mutex);
        w.lines.emplace_back(d.message);
    };
    jage::core::set_diagnostic_listener(on_diag, &warnings, nullptr);
    std::vector<std::string> issues;
    const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "terrain-twins", t, rig.loader(), issues, {}, point);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(issues.empty());
    const rn::GpuMaterial* rec = renderer.materials().record(mat);
    JAGE_CHECK(rec != nullptr && rec->normal_array != 0 && rec->mask_array != 0);
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, mat);
    (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
    rig.camera(true, {0, 5, 0}, 2);
    rig.sun();
    rn::DecalSettings s;
    s.technique = rn::DecalSettings::Technique::DBuffer;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
    // splat, normal, mask and control arrays and the decal buffers fill the five: the layer keeps the shared array, named once
    const bool slots = sh.device->capabilities().binding == jage::rhi::BindingModel::TextureSlots;
    const std::uint64_t errors = jage::core::errors_emitted();
    (void)rig.render();
    std::printf("    %s: %zu warnings%s%s\n", slots ? "texture slots" : "table device", warnings.lines.size(), warnings.lines.empty() ? "" : ": ", warnings.lines.empty() ? "" : warnings.lines[0].c_str());
    JAGE_CHECK(renderer.stats().dbuffer && jage::core::errors_emitted() == errors);
    JAGE_CHECK(warnings.lines.size() == (slots ? 1u : 0u));
    if (slots) JAGE_CHECK(warnings.lines[0].find("terrain-twins") != std::string::npos && warnings.lines[0].find("layer 1 splat") != std::string::npos);
}

JAGE_TEST(decalsgpu, normals_maos_emission_meshes_and_their_bias) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // emission: a black Unlit receiver shows the decal's emission (DBuffer's emissive pass, Screen Space's own)
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rn::MaterialAsset black = unlit_white();
        black.surface.base_color = {0, 0, 0, 1};
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("black", black));
        rn::MaterialAsset glow;
        glow.shader = "Decal";
        glow.decal.affects_albedo = false; glow.decal.affects_normal = false;
        glow.decal.affects_emission = true;
        glow.decal.emission_color = {0, 0.5f, 0, 1};
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("glow", glow), rn::DecalProjector{});
        rig.camera(true, {0, 5, 0}, 1);
        rn::DecalSettings s;
        s.technique = technique;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        JAGE_CHECK(std::fabs(linear_at(img, 64, 32, 32)[1] - 0.5f) < 0.01f && linear_at(img, 64, 4, 32)[1] < 0.01f);
    }
    // MAOS: a metallic decal on a white Lit receiver darkens its diffuse under the sun (metallic 1: no diffuse)
    {
        rn::Renderer& renderer = sh.renderer("");
        std::string error;
        Rig rig(renderer);
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        lit.surface.smoothness = 0;
        lit.surface.environment_reflections = false;
        lit.surface.specular_highlights = false;
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
        rn::MaterialAsset metal;
        metal.shader = "Decal";
        metal.decal.affects_albedo = false; metal.decal.affects_normal = false; metal.decal.affects_maos = true;
        metal.decal.metallic = 1; metal.decal.smoothness = 0;
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("metal", metal), rn::DecalProjector{});
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        JAGE_CHECK(linear_at(img, 64, 32, 32)[1] < linear_at(img, 64, 4, 32)[1] * 0.5f);
        // the normal: a decal normal pointing sideways turns the receiver's lighting away from the sun
        Rig rig2(renderer);
        rig2.images["tilted"] = solid(255, 128, 128, 255);  // tangent-space x: the normal along the decal's +x
        (void)rig2.receiver({0, 0, 0}, {}, rig2.plane, rig2.surface("lit", lit));
        rn::MaterialAsset bend;
        bend.shader = "Decal";
        bend.decal.affects_albedo = false; bend.decal.affects_normal_blend = false;
        bend.textures["Normal_Map"] = "tilted";
        (void)rig2.projector({0, 0.5f, 0}, kDown, rig2.decal("bend", bend), rn::DecalProjector{});
        rig2.camera(true, {0, 5, 0}, 1);
        rig2.sun();
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img2 = rig2.render();
        JAGE_CHECK(linear_at(img2, 64, 32, 32)[1] < linear_at(img2, 64, 4, 32)[1] * 0.9f);
    }
    // decal meshes: a quad 5 cm under the receiver draws only through a view bias of 6 cm, above it always
    struct MeshCase { float height; bool view_bias; rn::DecalSettings::Technique technique; bool covered; float bias = 0; };
    const MeshCase cases[] = {{0.002f, false, rn::DecalSettings::Technique::DBuffer, true}, {-0.05f, false, rn::DecalSettings::Technique::DBuffer, false},
                              {-0.05f, true, rn::DecalSettings::Technique::DBuffer, true}, {0.002f, false, rn::DecalSettings::Technique::ScreenSpace, true},
                              {-0.05f, false, rn::DecalSettings::Technique::ScreenSpace, false}, {-0.05f, true, rn::DecalSettings::Technique::ScreenSpace, true},
                              {-0.004f, false, rn::DecalSettings::Technique::DBuffer, true, -0.00005f},
                              {-0.004f, false, rn::DecalSettings::Technique::ScreenSpace, true, -0.00005f},
                              {0.004f, false, rn::DecalSettings::Technique::DBuffer, false, 0.00005f},
                              {0.004f, false, rn::DecalSettings::Technique::ScreenSpace, false, 0.00005f}};
    for (const MeshCase& c : cases) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("unlit", unlit_white()));
        rn::MaterialAsset sticker = decal_of("red");
        sticker.decal.mesh_depth_bias = c.bias;
        if (c.view_bias) { sticker.decal.mesh_bias_type = rn::DecalMeshBiasType::ViewBias; sticker.decal.mesh_view_bias = 0.06f; }
        (void)rig.receiver({0, c.height, 0}, {}, rig.quad, rig.decal("sticker", sticker), 1, true);
        rig.camera(false, {0, 3, 0}, 20, c.bias == 0 ? 0.05f : 0.02f);
        rn::DecalSettings s;
        s.technique = c.technique;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        const bool covered = linear_at(img, 64, 32, 32)[1] < 0.5f;
        if (covered != c.covered) std::printf("    mesh decal at %f bias %d technique %d\n", static_cast<double>(c.height), c.view_bias ? 1 : 0, static_cast<int>(c.technique));
        JAGE_CHECK(covered == c.covered);
        JAGE_CHECK(renderer.stats().decal_meshes == 1);
    }
}

JAGE_TEST(decalsgpu, both_techniques_shade_a_full_decal_alike_and_the_low_profile_takes_both) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // on a Lit receiver of smoothness 0 the DBuffer's red albedo and Screen Space's red surface (smoothness 0, metallic 0) shade alike
    std::vector<std::uint8_t> images[2];
    int k = 0;
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::DBuffer, rn::DecalSettings::Technique::ScreenSpace}) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        lit.surface.smoothness = 0;
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        rn::DecalSettings s;
        s.technique = technique;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        images[k++] = rig.render();
    }
    for (int c = 0; c < 3; ++c) JAGE_CHECK(std::abs(static_cast<int>(images[0][(32 * 64 + 32) * 4 + static_cast<std::size_t>(c)]) - static_cast<int>(images[1][(32 * 64 + 32) * 4 + static_cast<std::size_t>(c)])) <= 2);
    // the low profile: Screen Space by default, and the DBuffer through Lit's specialised variants when a project asks for it
    if (!rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    const std::string before = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    for (const rn::DecalSettings::Technique technique : {rn::DecalSettings::Technique::Automatic, rn::DecalSettings::Technique::DBuffer}) {
        rn::Renderer& renderer = sh.renderer("low");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
        (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        rn::DecalSettings s;
        s.technique = technique;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        const std::vector<std::uint8_t> img = rig.render();
        JAGE_CHECK(renderer.stats().dbuffer == (technique == rn::DecalSettings::Technique::DBuffer) && renderer.stats().decal_screen_space == (technique != rn::DecalSettings::Technique::DBuffer));
        const auto px = linear_at(img, 64, 32, 32);
        JAGE_CHECK(px[0] > px[1] * 3);
        // every opaque specialised Lit bucket reads the decal buffers exactly when the frame has them
        std::size_t specialised = 0;
        for (const rn::Bucket& b : renderer.buckets()) {
            if (b.program != 0 || b.transparent || (b.variant & rn::kLitSpecialised) == 0) continue;
            ++specialised;
            JAGE_CHECK(((b.variant & rn::kLitDBuffer) != 0) == (technique == rn::DecalSettings::Technique::DBuffer));
        }
        JAGE_CHECK(specialised > 0);
    }
    jage::shaders::set_default_profile(before);
}

// The low profile's screen-space decal shades with the main light split from the cluster's other lights.
JAGE_TEST(decalsgpu, a_low_profile_decal_shades_a_directional_fill_under_the_main_lights_shadow) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    if (!rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    const std::string before = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{before};
    rn::Renderer& renderer = sh.renderer("low");
    Rig rig(renderer);
    rig.images["white"] = solid(255, 255, 255, 255);
    rn::MaterialAsset black;
    black.shader = "Lit";
    black.surface.base_color = {0, 0, 0, 1};
    black.surface.smoothness = 0;
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("black", black));
    (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("white", decal_of("white")), rn::DecalProjector{});
    // a slab over the decal's -x half that only casts
    const std::uint32_t cube = renderer.meshes().add_primitive("rig/fill-slab", rn::make_cube(1));
    const jage::ecs::Entity slab = rig.receiver({-0.5f, 1.5f, 0}, {}, cube, rig.surface("slab", black));
    rig.world.get<jage::scene::Transform>(slab)->scale = {1.0f, 0.1f, 2.0f};
    rig.world.get<rn::MeshRenderer>(slab)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    rig.camera(true, {0, 5, 0}, 1);
    // no ambient and no reflections: what a pixel holds is the two lights' direct light
    {
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = rig.world.get<rn::Environment>(rig.world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
    }
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = rig.world.create(light_types), fill = rig.world.create(light_types);
    rig.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rig.world.get<jage::scene::Transform>(fill)->rotation = rn::quat_from_euler_degrees(-35, 180, 0);
    for (const jage::ecs::Entity e : {sun, fill}) { rn::Light* l = rig.world.get<rn::Light>(e); l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); }
    renderer.add_feature(std::make_unique<rn::DecalFeature>(rn::DecalSettings{}));
    rn::RenderSettings s;
    s.width = s.height = 64;
    s.msaa = 1;
    s.shadow_distance = 20;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    auto frame = [&](bool sun_on, bool sun_shadows, bool fill_on, bool option) {
        const float sv = sun_on ? 1.0f : 0.0f, fv = fill_on ? 1.0f : 0.0f;
        rn::Light* sl = rig.world.get<rn::Light>(sun);
        sl->color = {sv, sv, sv}; sl->shadows = sun_shadows;
        rn::Light* fl = rig.world.get<rn::Light>(fill);
        fl->color = {fv, fv, fv}; fl->shadows = false; fl->use_main_light_shadow = option;
        rig.world.advance_tick();
        std::vector<float> out;
        std::string error;
        JAGE_CHECK(renderer.render_to_float(rig.world, s, out, error));
        return out;
    };
    rn::fill_test::Frames f;
    f.dark = frame(false, true, false, false);
    f.unshadowed = frame(true, false, false, false);
    f.sun = frame(true, true, false, false);
    JAGE_CHECK(renderer.stats().decal_screen_space && !renderer.stats().dbuffer && renderer.stats().shadow_views > 0);
    f.fill_free = frame(true, true, true, false);
    f.fill_main = frame(true, true, true, true);
    // the receiver is black: but for its faint highlight, what is lit is the decal
    const rn::fill_test::Counts c = rn::fill_test::count(f, std::vector<bool>(64u * 64u, true));
    if (!c.holds(64)) c.print("decal");
    JAGE_CHECK(c.holds(64));
}

JAGE_TEST(decalsgpu, the_prepass_writes_the_layers_and_keeps_its_depth_only_when_a_feature_asks) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // cases: 0 ambient occlusion alone; 1 ambient occlusion and DBuffer decals; 2 the same with a decal mesh; 3 Screen Space decals with layers
    for (int c = 0; c < 4; ++c) {
        rn::Renderer& renderer = sh.renderer("");
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
        if (c != 0) (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
        if (c == 2) (void)rig.receiver({0, 0.01f, 0}, {}, rig.quad, rig.decal("sticker", decal_of("red")), 1, true);
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        if (c != 3) renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
        if (c != 0) {
            rn::DecalSettings s;
            s.technique = c == 3 ? rn::DecalSettings::Technique::ScreenSpace : rn::DecalSettings::Technique::DBuffer;
            s.decal_layers = c == 3;
            renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        }
        (void)rig.render();
        const rn::RenderStats& st = renderer.stats();
        if (st.prepass_layers != (c == 3) || st.prepass_zbuffer != (c == 2)) std::printf("    case %d: layers %d, depth kept %d\n", c, st.prepass_layers ? 1 : 0, st.prepass_zbuffer ? 1 : 0);
        JAGE_CHECK(st.depth_normals);
        JAGE_CHECK(st.prepass_layers == (c == 3));
        JAGE_CHECK(st.prepass_zbuffer == (c == 2));
    }
}

// Its own renderers: the statement counts the renderer's depth-normals pipelines, which an earlier case's frames must not have made.
JAGE_TEST(decalsgpu, decals_entering_the_view_change_no_prepass_pipeline) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    // Low-profile Lit buckets and Terrain Lit take kLitDBuffer in a DBuffer frame; their depth-normals pipelines do not
    const std::string before = jage::shaders::default_profile();
    for (const std::string& profile : {std::string(), std::string("low")}) {
        if (!profile.empty() && !rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); continue; }
        jage::shaders::set_default_profile(profile.empty() ? before : profile);
        rn::Renderer renderer(*sh.device);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        Rig rig(renderer);
        rig.images["red"] = solid(255, 0, 0, 255);
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
        const jage::ecs::Entity decal = rig.projector({40, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});  // out of view
        rig.camera(true, {0, 5, 0}, 1);
        rig.sun();
        rn::DecalSettings s;
        s.technique = rn::DecalSettings::Technique::DBuffer;
        renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
        (void)rig.render();
        JAGE_CHECK(renderer.stats().depth_normals && renderer.stats().decals == 0 && !renderer.stats().dbuffer);
        const std::size_t without = renderer.depth_normals_pipeline_count();
        rig.world.get<jage::scene::Transform>(decal)->position = {0, 0.5f, 0};  // into view
        (void)rig.render();
        JAGE_CHECK(renderer.stats().decals == 1 && renderer.stats().dbuffer);
        if (!profile.empty()) {
            bool reads = false;
            for (const rn::Bucket& b : renderer.buckets()) reads = reads || (b.variant & rn::kLitDBuffer) != 0;
            JAGE_CHECK(reads);  // the frame's buckets differ from the first frame's only in kLitDBuffer
        }
        JAGE_CHECK(renderer.depth_normals_pipeline_count() == without);
        rig.world.get<jage::scene::Transform>(decal)->position = {40, 0.5f, 0};  // out again
        (void)rig.render();
        JAGE_CHECK(renderer.depth_normals_pipeline_count() == without);
    }
    jage::shaders::set_default_profile(before);
}

// Bug: the fragment stage a gi.bounce switch asks for a screen-space decal counted as unfinished for good, so what waits for the worker never ended
JAGE_TEST(decalsgpu, a_screen_space_decal_leaves_nothing_unfinished_after_gi_bounce_is_switched) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    if (!rn::feature_refusal(sh.device->capabilities(), "gi.bounce").empty()) { std::printf("SKIPPED: no gi.bounce on this device\n"); return; }
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Rig rig(renderer);
    rig.images["red"] = solid(255, 0, 0, 255);
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("white", unlit_white()));
    (void)rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
    rig.camera(true, {0, 5, 0}, 1);
    rig.sun();
    rn::DecalSettings decals;
    decals.technique = rn::DecalSettings::Technique::ScreenSpace;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(decals));
    rn::RenderSettings settings;
    settings.width = settings.height = 64;
    settings.msaa = 1;
    settings.shadows = false;
    settings.scene_clipmap = rn::SceneClipmapTier::Low;
    std::vector<std::uint8_t> img;
    const auto frame = [&] {
        rig.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(rig.world, settings, img, error));
    };
    frame();
    renderer.set_threaded_pipelines(true, 0, 1);
    const std::uint64_t before = renderer.threaded_jobs_asked();
    settings.gi_bounce = rn::GiBounce::Pixel;
    int frames = 0;
    for (const jage::test::HangDeadline deadline(30.0); deadline.open() && (frames < 3 || renderer.threaded_jobs_unfinished() != 0); ++frames) { frame(); p::sleep_ns(5'000'000); }
    std::printf("    %d frames, %llu asked, %llu unfinished\n", frames, static_cast<unsigned long long>(renderer.threaded_jobs_asked() - before), static_cast<unsigned long long>(renderer.threaded_jobs_unfinished()));
    JAGE_CHECK(renderer.threaded_jobs_asked() > before && renderer.threaded_jobs_unfinished() == 0);
    renderer.set_threaded_pipelines(false);
}

// The first decal of a running world, and the last one gone, while the worker makes the surfaces' other form: they keep the form they drew with
JAGE_TEST(decalsgpu, a_surface_stays_while_its_decal_form_is_made) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    const std::string before = jage::shaders::default_profile();
    for (const std::string& profile : {std::string(), std::string("low")}) {
        if (!profile.empty() && !rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); continue; }
        jage::shaders::set_default_profile(profile.empty() ? before : profile);
        for (const bool enters : {true, false}) {
            rn::Renderer renderer(*sh.device);
            std::string error;
            JAGE_CHECK(renderer.init(error));
            Rig rig(renderer);
            rig.images["red"] = solid(255, 0, 0, 255);
            rn::MaterialAsset lit;
            lit.shader = "Lit";
            (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("lit", lit));
            const jage::schema::Vec3 seen{0, 0.5f, 0}, away{40, 0.5f, 0};
            const jage::ecs::Entity decal = rig.projector(enters ? away : seen, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
            rig.camera(true, {0, 5, 0}, 1);
            rig.sun();
            rn::DecalSettings s;
            s.technique = rn::DecalSettings::Technique::DBuffer;
            renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
            const auto corner = linear_at(rig.render(), 64, 2, 2);
            renderer.set_threaded_pipelines(true, 0, 100'000'000);
            rig.world.get<jage::scene::Transform>(decal)->position = enters ? seen : away;
            int frames = 0, bare = 0;
            bool turned = false;
            for (const jage::test::HangDeadline deadline(120.0); deadline.open() && !turned; ++frames) {
                const std::vector<std::uint8_t> img = rig.render();
                bare += std::abs(linear_at(img, 64, 2, 2)[1] - corner[1]) > 0.02f ? 1 : 0;
                const auto at = linear_at(img, 64, 32, 32);
                turned = enters ? at[0] > 0.05f && at[1] < 0.5f * at[0] : at[1] > 0.05f && std::abs(at[1] - corner[1]) < 0.02f;
                p::sleep_ns(5'000'000);
            }
            std::printf("    %s profile, the decal %s: %d frames until it did, %d of them without the surface\n", profile.empty() ? "default" : "low", enters ? "comes" : "goes", frames, bare);
            JAGE_CHECK(corner[1] > 0.05f && turned && bare == 0);
            renderer.set_threaded_pipelines(false);
        }
    }
    jage::shaders::set_default_profile(before);
}

// Its own renderer: the buffer count starts at none.
JAGE_TEST(decalsgpu, the_decal_buffers_are_released_after_the_idle_frames) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Rig rig(renderer);
    rig.images["red"] = solid(255, 0, 0, 255);
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("unlit", unlit_white()));
    const jage::ecs::Entity decal = rig.projector({0, 0.5f, 0}, kDown, rig.decal("red", decal_of("red")), rn::DecalProjector{});
    rig.camera(true, {0, 5, 0}, 1);
    rn::DecalSettings s;
    s.technique = rn::DecalSettings::Technique::DBuffer;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
    JAGE_CHECK(renderer.decal_buffer_count() == 0);
    (void)rig.render(16);
    JAGE_CHECK(renderer.decal_buffer_count() == 3);  // AlbedoNormalMAOS
    // out of view: the buffers stay for kDecalBufferIdleFrames frames and go with the next one
    rig.world.get<jage::scene::Transform>(decal)->position = {40, 0.5f, 0};
    for (std::uint32_t f = 0; f < rn::kDecalBufferIdleFrames; ++f) {
        (void)rig.render(16);
        JAGE_CHECK(renderer.decal_buffer_count() == 3);
    }
    (void)rig.render(16);
    JAGE_CHECK(renderer.decal_buffer_count() == 0);
    // back in view: created again, and the image is the first frame's
    rig.world.get<jage::scene::Transform>(decal)->position = {0, 0.5f, 0};
    const std::vector<std::uint8_t> img = rig.render(16);
    JAGE_CHECK(renderer.decal_buffer_count() == 3 && renderer.stats().dbuffer);
    JAGE_CHECK(linear_at(img, 16, 8, 8)[0] > 0.9f && linear_at(img, 16, 8, 8)[1] < 0.1f);
}

// Its own renderer: the anisotropic rule is renderer-wide state.
JAGE_TEST(decalsgpu, decal_maps_sample_with_their_textures_sampler_state) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Rig rig(renderer);
    rig.images["red"] = solid(255, 0, 0, 255);
    rig.images["mask"] = solid(255, 255, 255, 255);
    // The base map requests Point and Clamp. The mask uses the default sampler.
    jage::assets::SamplerSettings point;
    point.filter = jage::assets::TextureFilter::Point;
    point.wrap_u = point.wrap_v = jage::assets::TextureWrap::Clamp;
    const rn::MaterialTextureImportLoader load_import = [&](const std::string& reference, rn::MaterialTextureImport& out) {
        if (reference != "red") return false;
        out.sampler = point;
        return true;
    };
    rn::MaterialAsset a = decal_of("red");
    a.textures["Mask_Map"] = "mask";
    std::vector<std::string> issues;
    const std::uint32_t m = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "sampled", a, rig.loader(), issues, load_import);
    JAGE_CHECK(issues.empty());
    const rn::GpuDecalMaterial* rec = renderer.decal_materials().record(m);
    JAGE_CHECK(rec != nullptr);
    if (rec == nullptr) return;
    JAGE_CHECK(rec->base_sampler == renderer.textures().material_sampler(point, "red"));
    JAGE_CHECK(rec->mask_sampler == renderer.textures().material_sampler(jage::assets::SamplerSettings{}, "mask"));
    JAGE_CHECK(rec->normal_sampler == rec->mask_sampler && rec->emission_sampler == rec->mask_sampler);  // no texture: the importer's defaults
    JAGE_CHECK(rec->base_sampler != rec->mask_sampler);
    // Changing anisotropic filtering updates the decal samplers with the other materials.
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, rig.surface("unlit", unlit_white()));
    (void)rig.projector({0, 0.5f, 0}, kDown, m, rn::DecalProjector{});
    rig.camera(true, {0, 5, 0}, 1);
    rn::DecalSettings s;
    s.technique = rn::DecalSettings::Technique::DBuffer;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
    rn::RenderSettings settings;
    settings.width = settings.height = 32;
    settings.msaa = 1;
    settings.shadows = false;
    settings.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    rig.world.advance_tick();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(rig.world, settings, img, error));
    JAGE_CHECK(renderer.textures().anisotropic_filtering() == jage::assets::AnisotropicFiltering::ForceEnable);
    rec = renderer.decal_materials().record(m);
    JAGE_CHECK(rec->base_sampler == renderer.textures().material_sampler(point, "red"));
    JAGE_CHECK(rec->mask_sampler == renderer.textures().material_sampler(jage::assets::SamplerSettings{}, "mask"));
    JAGE_CHECK(linear_at(img, 32, 16, 16)[0] > 0.9f && linear_at(img, 32, 16, 16)[1] < 0.1f);
}

// A decal map from a 16-bit file takes 8 bits, each sample rounded to nearest, as the UI's images; a float one is an issue naming it
JAGE_TEST(decalsgpu, a_sixteen_bit_decal_map_loads_as_eight_bit_and_a_float_one_is_an_issue) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Rig rig(renderer);
    jage::assets::Image wide;
    jage::assets::convert(solid(200, 100, 50, 255), jage::assets::PixelFormat::RGBA16, wide);
    rig.images["wide"] = wide;
    jage::assets::Image hdr;
    jage::assets::convert(solid(200, 100, 50, 255), jage::assets::PixelFormat::RGBA32F, hdr);
    rig.images["float"] = hdr;
    std::vector<std::string> issues;
    const std::uint32_t m = rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "wide-decal", decal_of("wide"), rig.loader(), issues);
    const rn::GpuDecalMaterial* rec = renderer.decal_materials().record(m);
    const jage::rhi::TextureHandle base = renderer.textures().texture("wide");
    std::printf("    16-bit: %zu issues, format %d\n", issues.size(), base.valid() ? static_cast<int>(sh.device->texture_desc(base).format) : -1);
    JAGE_CHECK(issues.empty() && rec != nullptr && rec->base_map != 0);
    JAGE_CHECK(base.valid() && sh.device->texture_desc(base).format == jage::rhi::Format::RGBA8Srgb);
    std::vector<std::string> refused;
    (void)rn::add_decal_material_asset(renderer.decal_materials(), renderer.textures(), "float-decal", decal_of("float"), rig.loader(), refused);
    std::printf("    float: %s\n", refused.empty() ? "no issue" : refused[0].c_str());
    JAGE_CHECK(refused.size() == 1 && refused[0].find("Base_Map: texture float") != std::string::npos && refused[0].find("32-bit float") != std::string::npos);
}

// a projector bound to a removed decal material draws as unbound after its slot is reused
JAGE_TEST(decalsgpu, a_removed_decal_materials_handle_names_nothing_after_a_new_material_takes_its_slot) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "decal rendering")) return;
    rn::Renderer& renderer = sh.renderer("");
    Rig rig(renderer);
    rig.images["handles/red"] = solid(255, 0, 0, 255);
    rig.images["handles/green"] = solid(0, 255, 0, 255);
    rn::DecalMaterialStore& ds = renderer.decal_materials();
    const std::uint32_t m = rig.surface("unlit", unlit_white());
    (void)rig.receiver({0, 0, 0}, {}, rig.plane, m);
    const std::uint32_t red = rig.decal("handles/red-decal", decal_of("handles/red"));
    (void)rig.projector({0, 0.5f, 0}, kDown, red, rn::DecalProjector{});
    rig.camera(true, {0, 5, 0}, 1);
    rig.sun();
    rn::DecalSettings s;
    s.technique = rn::DecalSettings::Technique::DBuffer;
    renderer.add_feature(std::make_unique<rn::DecalFeature>(s));
    const std::array<float, 3> drawn = linear_at(rig.render(), 64, 32, 32);
    JAGE_CHECK(drawn[0] > 0.98f && drawn[1] < 0.02f);
    JAGE_CHECK(ds.remove("handles/red-decal"));
    const std::uint32_t green = rig.decal("handles/green-decal", decal_of("handles/green"));
    const std::uint64_t stale = ds.stale_lookups();
    const std::array<float, 3> kept = linear_at(rig.render(), 64, 32, 32);
    std::printf("    removed 0x%08x, the next decal material 0x%08x; the projector kept on the removed one: %.3f %.3f %.3f\n", red, green, static_cast<double>(kept[0]), static_cast<double>(kept[1]), static_cast<double>(kept[2]));
    JAGE_CHECK(rn::DecalMaterialStore::gpu_index(green) == rn::DecalMaterialStore::gpu_index(red) && green != red);
    JAGE_CHECK(ds.stale_lookups() > stale);
    JAGE_CHECK(ds.record(red) == nullptr && ds.key(red).empty() && ds.window(red) == 0u);
    JAGE_CHECK(ds.find("handles/red-decal") == rn::DecalMaterialStore::kNoMaterial && ds.find("handles/green-decal") == green && ds.record(green) != nullptr);
    JAGE_CHECK(kept[0] > 0.98f && kept[1] > 0.98f && kept[2] > 0.98f);  // the white receiver, no decal
}
