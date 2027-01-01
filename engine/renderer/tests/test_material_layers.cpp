// Layered surfaces, particles and terrain (manual 15): material properties, blend states and reference pixels.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <array>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <tuple>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "cache_frame.hpp"
#include "graph_fixtures.hpp"
#include "texture_texels.hpp"

namespace rn = jage::renderer;
namespace p = jage::platform;
namespace sc = jage::schema;
namespace json = jage::core::json;

namespace {
bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }
// The device and one renderer per shader profile for the process of the urpshadersgpu suite; a case takes the renderer without features and names its textures, meshes and materials apart from every other case's.
struct Shared {
    std::unique_ptr<jage::rhi::Device> device;
    std::map<std::string, std::unique_ptr<rn::Renderer>> renderers;
    Shared() {
        device = jage::test::try_create_native_device("urp-shader-tests", true);
        if (device && !jage::jobs::started()) jage::jobs::start();
    }
    // the profile ("" the build's) is already the default one when its renderer starts, and stays so while it is used
    rn::Renderer& renderer(const std::string& profile = {}) {
        std::unique_ptr<rn::Renderer>& slot = renderers[profile];
        if (!slot) {
            slot = std::make_unique<rn::Renderer>(*device);
            std::string error;
            JAGE_CHECK(slot->init(error));
        }
        while (!slot->features().empty()) (void)slot->remove_feature(std::string(slot->features().front()->name()));
        return *slot;
    }
};
Shared& shared() {
    static Shared s;
    return s;
}
float srgb_to_linear(std::uint8_t v) { const float c = static_cast<float>(v) / 255.0f; return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
std::uint8_t linear_to_srgb8(float v) { v = std::clamp(v, 0.0f, 1.0f); v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f; return static_cast<std::uint8_t>(v * 255.0f + 0.5f); }
}  // namespace

// ---- data side ----------------------------------------------------------------------------------

JAGE_TEST(urpshaders, schema_types_carry_the_urp_property_names_and_round_trip) {
    rn::link_material_types();
    const sc::Type* surface = sc::find_type("UrpSurfaceMaterial");
    const sc::Type* particle = sc::find_type("UrpParticleMaterial");
    const sc::Type* terrain = sc::find_type("UrpTerrainMaterial");
    const sc::Type* layer = sc::find_type("UrpTerrainLayer");
    JAGE_CHECK(surface != nullptr && particle != nullptr && terrain != nullptr && layer != nullptr);
    if (surface == nullptr || particle == nullptr || terrain == nullptr || layer == nullptr) return;
    auto has = [](const sc::Type* t, std::string_view n) { for (const sc::Field& f : t->fields) if (f.name == n) return true; return false; };
    for (const char* n : {"_BaseColor", "_ClearCoat", "_ClearCoatMask", "_ClearCoatSmoothness", "_DetailAlbedoMapScale", "_DetailAlbedoMap_ST", "_Parallax", "_Blend", "_BlendModePreserveSpecular", "_SmoothnessTextureChannel", "_ReceiveShadows", "_ToonSteps"}) JAGE_CHECK(has(surface, n));
    for (const char* n : {"_ColorMode", "_FlipbookBlending", "_SoftParticlesEnabled", "_SoftParticlesNearFadeDistance", "_CameraFadingEnabled", "_DistortionEnabled", "_DistortionStrength", "_DistortionBlend", "_SmoothnessSource", "_SixWay", "_SixWayAbsorption", "_SixWayAmbient"}) JAGE_CHECK(has(particle, n));
    for (const char* n : {"_EnableHeightBlend", "_HeightTransition", "basemap_distance", "layers"}) JAGE_CHECK(has(terrain, n));
    for (const char* n : {"m_TileSize", "m_DiffuseRemapMax", "m_MaskMapRemapMin", "m_SmoothnessSource"}) JAGE_CHECK(has(layer, n));
    JAGE_CHECK(rn::material_family("ParticlesSimpleLit") == rn::MaterialFamily::Particles && rn::material_family("TerrainLit") == rn::MaterialFamily::Terrain && rn::material_family("ComplexLit") == rn::MaterialFamily::Surface);
    JAGE_CHECK(rn::material_shaders().size() == 18);  // the library, Decal, JAGE/Water, JAGE/Sprite-Unlit and the four skies
    // every family round-trips through the JSON the schema writes
    rn::MaterialAsset coat;
    coat.name = "coat"; coat.shader = "ComplexLit";
    coat.surface.clear_coat = true; coat.surface.clear_coat_mask = 0.75f; coat.surface.blend = rn::BlendMode::Additive; coat.surface.surface = rn::SurfaceType::Transparent;
    rn::MaterialAsset smoke;
    smoke.name = "smoke"; smoke.shader = "ParticlesLit";
    smoke.particle.color_mode = rn::ParticleColorMode::Difference; smoke.particle.soft_particles = true; smoke.particle.soft_particles_far = 2.5f;
    smoke.particle.six_way = true; smoke.particle.six_way_absorption = 0.35f; smoke.particle.six_way_ambient = 1.25f;
    const auto sw_slots = smoke.texture_slots();
    JAGE_CHECK(std::find(sw_slots.begin(), sw_slots.end(), "_PositiveLightmap") != sw_slots.end() &&
               std::find(sw_slots.begin(), sw_slots.end(), "_NegativeLightmap") != sw_slots.end());
    JAGE_CHECK((smoke.record().features & rn::GpuMaterial::kFeatureSixWaySmoke) != 0);
    rn::MaterialAsset ground;
    ground.name = "ground"; ground.shader = "TerrainLit";
    ground.terrain.layers.resize(5);
    ground.terrain.layers[3].tile_size = {7, 8};
    ground.terrain.layers[4].smoothness_source = rn::TerrainSmoothnessSource::DiffuseAlpha;
    ground.textures["_Splat3"] = "textures/rock.png";
    ground.textures["_Control1"] = "textures/control1.png";
    for (const rn::MaterialAsset* a : {&coat, &smoke, &ground}) {
        const json::Value v = a->to_json();
        JAGE_CHECK(v.find("schema") != nullptr && v.find("schema")->as_string() == rn::material_schema_type(a->family()));
        rn::MaterialAsset b;
        std::string error;
        JAGE_CHECK(b.from_json(v, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(json::write(b.to_json()) == json::write(v));
    }
    rn::MaterialAsset back;
    std::string error;
    JAGE_CHECK(back.from_json(ground.to_json(), error) && back.terrain.layers.size() == 5 && near(back.terrain.layers[3].tile_size.y, 8) && back.terrain.layers[4].smoothness_source == rn::TerrainSmoothnessSource::DiffuseAlpha);
    // unknown shaders and wrong types are named
    json::Value bad;
    json::ParseError perr;
    JAGE_CHECK(json::parse(R"({"format":"jage-material","version":2,"name":"x","shader":"Standard","properties":{}})", bad, perr) && !back.from_json(bad, error) && error.find("Standard") != std::string::npos);
    JAGE_CHECK(json::parse(R"({"format":"jage-material","version":2,"name":"x","shader":"ParticlesLit","properties":{"_ColorMode":"sparkle"}})", bad, perr) && !back.from_json(bad, error) && error.find("_ColorMode") != std::string::npos);
}

JAGE_TEST(urpshaders, matte_default_smoothness_and_legacy_version_compatibility) {
    rn::link_material_types();
    // new material assets, runtime materials and GPU fallback records start matte at 0.15
    rn::MaterialAsset lit;
    lit.name = "matte";
    lit.shader = "Lit";
    JAGE_CHECK(near(lit.surface.smoothness, rn::kDefaultSmoothness) && near(lit.record().smoothness, 0.15f));
    const json::Value lit_json = lit.to_json();
    JAGE_CHECK(lit_json.find("version") != nullptr && lit_json.find("version")->as_int() == 3);
    JAGE_CHECK(lit_json.find("properties") != nullptr && lit_json.find("properties")->find("_Smoothness") != nullptr &&
               near(static_cast<float>(lit_json.find("properties")->find("_Smoothness")->as_double()), 0.15f));
    rn::MaterialAsset part;
    part.shader = "ParticlesLit";
    rn::MaterialAsset decal;
    decal.shader = "Decal";
    JAGE_CHECK(near(part.particle.smoothness, 0.15f) && near(decal.decal.smoothness, 0.15f));
    JAGE_CHECK(near(rn::GpuMaterial{}.smoothness, 0.15f) && near(rn::GpuDecalMaterial{}.smoothness, 0.15f));
    float rt_smooth = -1.0f;
    JAGE_CHECK(rn::RuntimeMaterial("Lit").get_float("_Smoothness", rt_smooth) && near(rt_smooth, 0.15f));
    JAGE_CHECK(rn::RuntimeMaterial("ParticlesLit").get_float("_Smoothness", rt_smooth) && near(rt_smooth, 0.15f));

    // files without _Smoothness keep 0.5 in versions 1 and 2 and read 0.15 in version 3 across surface, particle and decal shaders
    const auto load_smooth = [](const std::string& text, float& out_smooth, rn::MaterialAsset* out_asset = nullptr) {
        json::Value doc;
        json::ParseError pe;
        std::string err;
        rn::MaterialAsset a;
        if (!json::parse(text, doc, pe) || !a.from_json(doc, err)) return false;
        out_smooth = a.family() == rn::MaterialFamily::Particles ? a.particle.smoothness
                   : a.family() == rn::MaterialFamily::Decal ? a.decal.smoothness
                   : a.surface.smoothness;
        if (out_asset != nullptr) *out_asset = a;
        return true;
    };
    for (const char* shader : {"Lit", "ParticlesLit", "Decal"}) {
        for (const int ver : {1, 2, 3}) {
            const float want = ver < 3 ? 0.5f : 0.15f;
            float sm_empty = -1.0f, sm_no_props = -1.0f;
            rn::MaterialAsset saved;
            const std::string with_empty = std::string(R"({"format":"jage-material","version":)") + std::to_string(ver) + R"(,"name":"x","shader":")" + shader + R"(","properties":{}})";
            const std::string without_props = std::string(R"({"format":"jage-material","version":)") + std::to_string(ver) + R"(,"name":"x","shader":")" + shader + R"("})";
            JAGE_CHECK(load_smooth(with_empty, sm_empty, &saved) && near(sm_empty, want));
            JAGE_CHECK(load_smooth(without_props, sm_no_props) && near(sm_no_props, want));
            // saving a loaded v1/v2 material upgrades it to v3 while keeping its 0.5 smoothness explicitly
            const json::Value out = saved.to_json();
            JAGE_CHECK(out.find("version") != nullptr && out.find("version")->as_int() == 3);
            JAGE_CHECK(out.find("properties") != nullptr && out.find("properties")->find("_Smoothness") != nullptr &&
                       near(static_cast<float>(out.find("properties")->find("_Smoothness")->as_double()), want));
        }
    }
    // explicit values in old and new versions are kept unchanged; version 4 is refused as a newer engine file
    float sm_explicit = -1.0f;
    JAGE_CHECK(load_smooth(R"({"format":"jage-material","version":2,"name":"x","shader":"Lit","properties":{"_Smoothness":0.25}})", sm_explicit) && near(sm_explicit, 0.25f));
    JAGE_CHECK(load_smooth(R"({"format":"jage-material","version":3,"name":"x","shader":"Lit","properties":{"_Smoothness":0.5}})", sm_explicit) && near(sm_explicit, 0.5f));
    json::Value v4;
    json::ParseError pe4;
    std::string err4;
    rn::MaterialAsset m4;
    JAGE_CHECK(json::parse(R"({"format":"jage-material","version":4,"name":"x","shader":"Lit","properties":{}})", v4, pe4) && !m4.from_json(v4, err4) && err4.find("newer engine") != std::string::npos);
}

JAGE_TEST(urpshaders, render_states_follow_surface_type_blend_mode_and_render_face) {
    using F = jage::rhi::BlendFactor;
    // the states of manual 15, "The GPU record and render states"
    const rn::RenderState opaque = rn::urp_render_state(rn::SurfaceType::Opaque, rn::BlendMode::Additive, true, rn::RenderFace::Front);
    JAGE_CHECK(!opaque.blend && opaque.depth_write && opaque.cull == 2);
    const rn::RenderState alpha = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, false, rn::RenderFace::Both);
    JAGE_CHECK(alpha.blend && !alpha.depth_write && alpha.cull == 0 && alpha.src_color == F::SrcAlpha && alpha.dst_color == F::OneMinusSrcAlpha && alpha.src_alpha == F::One && alpha.dst_alpha == F::OneMinusSrcAlpha);
    const rn::RenderState preserve = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Alpha, true, rn::RenderFace::Front);
    JAGE_CHECK(preserve.src_color == F::One && preserve.dst_color == F::OneMinusSrcAlpha);
    const rn::RenderState premul = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Premultiply, true, rn::RenderFace::Front);
    JAGE_CHECK(premul.src_color == F::One && premul.dst_color == F::OneMinusSrcAlpha && premul.src_alpha == F::One);
    const rn::RenderState add = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Additive, false, rn::RenderFace::Back);
    JAGE_CHECK(add.src_color == F::SrcAlpha && add.dst_color == F::One && add.src_alpha == F::One && add.dst_alpha == F::One && add.cull == 1);
    const rn::RenderState mul = rn::urp_render_state(rn::SurfaceType::Transparent, rn::BlendMode::Multiply, true, rn::RenderFace::Front);
    JAGE_CHECK(mul.src_color == F::DstColor && mul.dst_color == F::Zero && mul.src_alpha == F::Zero && mul.dst_alpha == F::One);  // preserve specular never applies to multiply
    for (const rn::RenderState& s : {opaque, alpha, preserve, premul, add, mul}) {
        const std::uint32_t packed = rn::make_render_state(s);
        const rn::RenderState u = rn::unpack_render_state(packed);
        JAGE_CHECK(packed != 0 && u.blend == s.blend && u.depth_write == s.depth_write && u.cull == s.cull && u.src_color == s.src_color && u.dst_color == s.dst_color && u.src_alpha == s.src_alpha && u.dst_alpha == s.dst_alpha);
    }
    // a record without a state (the renderer test scene's records) reads its flags as before
    rn::GpuMaterial legacy;
    legacy.flags = rn::kTransparent | rn::kDoubleSided;
    const rn::RenderState l = rn::material_render_state(legacy);
    JAGE_CHECK(l.blend && l.src_color == F::SrcAlpha && !l.depth_write && l.cull == 0);
}

// ---- GPU ----------------------------------------------------------------------------------------
namespace {
// a camera looking down -z from (0, 0, distance) at a quad of `size` at the origin
struct QuadScene {
    jage::ecs::World world;
    jage::ecs::Entity camera;
    std::uint64_t next = 9000;
    jage::ecs::Entity add(rn::Renderer& r, const sc::Vec3& pos, std::uint32_t mesh, std::uint32_t material, const sc::Quat& rot = {}) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        world.get<jage::scene::Transform>(e)->position = pos;
        world.get<jage::scene::Transform>(e)->rotation = rot;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next++; mr->material.id = next++;
        r.bind_mesh(mr->mesh.id, mesh);
        r.bind_material(mr->material.id, material);
        world.advance_tick();
        return e;
    }
    void make_camera(const sc::Vec3& pos, const sc::Quat& rot, const jage::schema::Color& clear) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(types);
        world.get<jage::scene::Transform>(camera)->position = pos;
        world.get<jage::scene::Transform>(camera)->rotation = rot;
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->fov = 40; c->msaa = 1; c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = clear;
        world.advance_tick();
    }
};
rn::RenderSettings small_settings() {
    rn::RenderSettings s;
    s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false;
    return s;
}
const std::uint8_t* pixel(const std::vector<std::uint8_t>& img, std::uint32_t w, std::uint32_t x, std::uint32_t y) { return &img[(static_cast<std::size_t>(y) * w + x) * 4]; }
// the spread of red over the square [from, to) of a w-wide image
int red_spread(const std::vector<std::uint8_t>& img, std::uint32_t w, std::uint32_t from, std::uint32_t to) {
    int lo = 255, hi = 0;
    for (std::uint32_t y = from; y < to; ++y) for (std::uint32_t x = from; x < to; ++x) { lo = std::min<int>(lo, pixel(img, w, x, y)[0]); hi = std::max<int>(hi, pixel(img, w, x, y)[0]); }
    return hi - lo;
}
jage::assets::Image solid_image(std::uint32_t size, float r, float g, float b, float a) {
    jage::assets::Image img;
    img.width = img.height = size;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = linear_to_srgb8(r); img.pixels[i + 1] = linear_to_srgb8(g); img.pixels[i + 2] = linear_to_srgb8(b); img.pixels[i + 3] = static_cast<std::uint8_t>(a * 255.0f + 0.5f); }
    return img;
}
}  // namespace

JAGE_TEST(urpshadersgpu, layered_surfaces_particles_and_terrain_match_the_reference) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    jage::ecs::World world;
    rn::UrpShaderScene us;
    JAGE_CHECK(rn::build_urp_shader_scene(renderer, world, us, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const rn::RenderSettings settings = rn::urp_shader_scene_settings();
    std::vector<std::uint8_t> first, second, ref;
    JAGE_CHECK(renderer.render_to_image(world, settings, first, error));
    const rn::GpuMaterial* def_mat = renderer.materials().record(renderer.materials().default_material());
    JAGE_CHECK(def_mat != nullptr && near(def_mat->smoothness, rn::kDefaultSmoothness));
    // the low profile (the GL classes) makes neither camera copy for the particles
    const bool low = renderer.low_profile();
    JAGE_CHECK(renderer.stats().basemap_bakes == 1 && renderer.stats().depth_texture != low && renderer.stats().opaque_texture != low);
    JAGE_CHECK(renderer.render_to_image(world, settings, second, error));
    JAGE_CHECK(renderer.stats().basemap_bakes == 0 && first == second);
    // the backend's own reference (D3D12 has its set: the mip level of a strongly minified texture is the GPU's)
    const std::string ref_path = std::string(JAGE_RENDERER_REFS) + "/" + rn::urp_shader_scene_reference_name(sh.device->capabilities().backend);
    if (jage::test::load_reference(ref_path, first, ref, rn::owns_reference(sh.device->capabilities().backend))) {
        const std::size_t diff = jage::rhi::compare_reference(first, ref, 4);
        if (diff != 0) { std::printf("    %zu bytes differ from %s\n", diff, ref_path.c_str()); jage::test::keep_actual(ref_path, first); }
        JAGE_CHECK(diff == 0);
    }
    // without the pipeline asset's camera textures the soft and distorting particles draw without them
    rn::RenderSettings plain = settings;
    plain.requires_depth_texture = false;
    plain.requires_opaque_texture = false;
    std::vector<std::uint8_t> without;
    JAGE_CHECK(renderer.render_to_image(world, plain, without, error) && !renderer.stats().depth_texture && !renderer.stats().opaque_texture && (without != first) != low);
}

JAGE_TEST(urpshadersgpu, particle_color_modes_flipbooks_and_blends_match_the_expected_pixels) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["base"] = solid_image(4, 0.25f, 0.5f, 0.75f, 1);
    // a 2x2 flipbook of solid frames: red, green / blue, white
    jage::assets::Image flip;
    flip.width = flip.height = 8;
    flip.pixels.resize(8 * 8 * 4);
    for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 8; ++x) {
        const int cell = (y < 4 ? 0 : 2) + (x < 4 ? 0 : 1);
        const std::uint8_t c[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 255}};
        std::uint8_t* px = &flip.pixels[(y * 8 + x) * 4];
        px[0] = c[cell][0]; px[1] = c[cell][1]; px[2] = c[cell][2]; px[3] = 255;
    }
    images["flip"] = flip;
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const float particle_color[4] = {0.8f, 0.4f, 0.2f, 1};
    const float full[4] = {0, 0, 1, 1};
    // Compare the centre of an opaque unlit particle with each colour mode in linear RGB.
    const float base[3] = {0.25f, 0.5f, 0.75f};
    for (const rn::ParticleColorMode mode : {rn::ParticleColorMode::Multiply, rn::ParticleColorMode::Additive, rn::ParticleColorMode::Subtractive, rn::ParticleColorMode::Overlay, rn::ParticleColorMode::Color, rn::ParticleColorMode::Difference}) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        rn::MaterialAsset a;
        a.shader = "ParticlesUnlit";
        a.particle.color_mode = mode;
        a.textures["_BaseMap"] = "base";
        const std::string key = "mode" + std::to_string(static_cast<int>(mode));
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), key, a, load, issues);
        const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, particle_color);
        const std::uint32_t mesh = renderer.meshes().add_vertices("quad-" + key, q.vertices, q.indices);
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), img, error));
        // the vertex colour reaches the shader as stored (UNORM8 of the value)
        const float pc[3] = {std::round(particle_color[0] * 255) / 255, std::round(particle_color[1] * 255) / 255, std::round(particle_color[2] * 255) / 255};
        const float b[3] = {srgb_to_linear(linear_to_srgb8(base[0])), srgb_to_linear(linear_to_srgb8(base[1])), srgb_to_linear(linear_to_srgb8(base[2]))};
        float expect[3];
        for (int c = 0; c < 3; ++c) {
            switch (mode) {
                case rn::ParticleColorMode::Additive: expect[c] = b[c] + pc[c]; break;
                case rn::ParticleColorMode::Subtractive: expect[c] = std::max(b[c] - pc[c], 0.0f); break;
                case rn::ParticleColorMode::Color: expect[c] = (b[0] + b[1] + b[2]) / 3 * pc[c]; break;
                case rn::ParticleColorMode::Difference: expect[c] = std::fabs(b[c] - pc[c]); break;
                case rn::ParticleColorMode::Overlay: expect[c] = b[c] <= 0.5f ? 2 * b[c] * pc[c] : 1 - 2 * (1 - b[c]) * (1 - pc[c]); break;
                default: expect[c] = b[c] * pc[c]; break;
            }
        }
        const std::uint8_t* px = pixel(img, 64, 32, 32);
        bool ok = true;
        for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(px[c]) - static_cast<int>(linear_to_srgb8(expect[c]))) > 2) ok = false;
        if (!ok) std::printf("    mode %d: %u %u %u, expected %u %u %u\n", static_cast<int>(mode), px[0], px[1], px[2], linear_to_srgb8(expect[0]), linear_to_srgb8(expect[1]), linear_to_srgb8(expect[2]));
        JAGE_CHECK(ok);
    }
    // flipbook blending: frame 0 (red) to frame 1 (green) by the AnimBlend stream
    for (const float blend : {0.0f, 0.25f, 1.0f}) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        rn::MaterialAsset a;
        a.shader = "ParticlesUnlit";
        a.particle.flipbook_blending = true;
        a.textures["_BaseMap"] = "flip";
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "flipbook", a, load, issues);
        const float f0[4] = {0.05f, 0.05f, 0.45f, 0.45f}, f1[4] = {0.55f, 0.05f, 0.95f, 0.45f}, white[4] = {1, 1, 1, 1};
        const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, f0, f1, blend, white);
        const std::uint32_t mesh = renderer.meshes().add_vertices("flip-" + std::to_string(blend), q.vertices, q.indices);
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), img, error));
        const std::uint8_t* px = pixel(img, 64, 32, 32);
        const std::uint8_t r = linear_to_srgb8(1 - blend), g = linear_to_srgb8(blend);
        JAGE_CHECK(std::abs(px[0] - r) <= 2 && std::abs(px[1] - g) <= 2 && px[2] <= 2);
    }
    // blend modes over a clear colour: additive adds alpha-weighted colour, multiply scales the background
    const float bg = 0.25f;
    for (const rn::BlendMode mode : {rn::BlendMode::Additive, rn::BlendMode::Multiply, rn::BlendMode::Alpha, rn::BlendMode::Premultiply}) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {bg, bg, bg, 1});
        rn::MaterialAsset a;
        a.shader = "ParticlesUnlit";
        a.particle.surface = rn::SurfaceType::Transparent;
        a.particle.blend = mode;
        a.particle.preserve_specular = false;
        a.particle.base_color = {0.5f, 0.25f, 1, 0.5f};
        const std::string key = "blend" + std::to_string(static_cast<int>(mode));
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), key, a, load, issues);
        const float white[4] = {1, 1, 1, 1};
        const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
        const std::uint32_t mesh = renderer.meshes().add_vertices("quad-" + key, q.vertices, q.indices);
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), img, error));
        const float src[3] = {0.5f, 0.25f, 1}, alpha = 0.5f;
        float expect[3];
        for (int c = 0; c < 3; ++c) {
            switch (mode) {
                case rn::BlendMode::Additive: expect[c] = bg + src[c] * alpha; break;
                case rn::BlendMode::Multiply: expect[c] = bg * (1 + (src[c] - 1) * alpha); break;  // white is the neutral multiplier
                case rn::BlendMode::Premultiply: expect[c] = src[c] + bg * (1 - alpha); break;     // the colour is taken as premultiplied
                default: expect[c] = src[c] * alpha + bg * (1 - alpha); break;
            }
        }
        const std::uint8_t* px = pixel(img, 64, 32, 32);
        bool ok = true;
        for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(px[c]) - static_cast<int>(linear_to_srgb8(expect[c]))) > 2) ok = false;
        if (!ok) std::printf("    blend %d: %u %u %u, expected %u %u %u\n", static_cast<int>(mode), px[0], px[1], px[2], linear_to_srgb8(expect[0]), linear_to_srgb8(expect[1]), linear_to_srgb8(expect[2]));
        JAGE_CHECK(ok);
    }
    JAGE_CHECK(issues.empty());
}

// Pre-exposure exactly once (manual 15, "Where pre-exposure applies"), at EV100 14 where it is 2: a Multiply factor stays dimensionless,
// distortion shows the scene behind as it is, Baked Lit takes it like Lit, a solid background takes it like the sky.
JAGE_TEST(urpshadersgpu, multiply_distortion_baked_lit_and_the_background_take_the_exposure_once) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    int serial = 0;
    auto add = [&](const rn::MaterialAsset& a) { return rn::add_material_asset(renderer.materials(), renderer.textures(), "ev14-" + std::to_string(serial++), a, none, issues); };
    rn::MaterialAsset wall_asset;
    wall_asset.shader = "Unlit";
    wall_asset.surface.base_color = {0.2f, 0.2f, 0.2f, 1};
    const std::uint32_t wall = add(wall_asset);
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 4, 4, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("ev14-quad", q.vertices, q.indices);
    // the centre's red at EV100 `ev`: the wall (or the clear colour 0.2 without it) and a quad in front with `front`
    auto centre = [&](const rn::MaterialAsset* front, bool with_wall, float ev, float ambient) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0.2f, 0.2f, 0.2f, 1});
        qs.world.get<rn::Camera>(qs.camera)->ev100 = ev;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = qs.world.create(types);
        rn::Environment* env = qs.world.get<rn::Environment>(e);
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {ambient, ambient, ambient, 1}; env->reflection_intensity = 0;
        qs.world.advance_tick();
        if (with_wall) (void)qs.add(renderer, {0, 0, -1}, quad, wall);
        if (front != nullptr) (void)qs.add(renderer, {0, 0, 0}, quad, add(*front));
        rn::RenderSettings s = small_settings();
        s.requires_opaque_texture = true;
        s.opaque_downsampling = 0;
        std::vector<float> px;
        JAGE_CHECK(renderer.render_to_float(qs.world, s, px, error));
        return px.empty() ? -1.0 : static_cast<double>(px[(32u * 64u + 32u) * 4u]);
    };
    bool ok = true;
    auto expect = [&](const char* what, double got, double want) {
        const bool good = std::fabs(got - want) <= 0.002 + 0.01 * want;
        std::printf("    %s: %.4f, expected %.4f%s\n", what, got, want, good ? "" : "  <--");
        ok = ok && good;
    };
    expect("the wall at EV100 14", centre(nullptr, true, 14, 0), 0.4);
    expect("the clear colour at EV100 14", centre(nullptr, false, 14, 0), 0.4);
    for (const float alpha : {1.0f, 0.0f}) {
        rn::MaterialAsset mul;
        mul.shader = "ParticlesUnlit";
        mul.particle.surface = rn::SurfaceType::Transparent;
        mul.particle.blend = rn::BlendMode::Multiply;
        mul.particle.preserve_specular = false;
        mul.particle.base_color = {0.5f, 0.5f, 0.5f, alpha};
        expect(alpha > 0 ? "a Multiply particle of 0.5" : "a Multiply particle at alpha 0", centre(&mul, true, 14, 0), alpha > 0 ? 0.2 : 0.4);
    }
    rn::MaterialAsset unlit_mul;
    unlit_mul.shader = "Unlit";
    unlit_mul.surface.surface = rn::SurfaceType::Transparent;
    unlit_mul.surface.blend = rn::BlendMode::Multiply;
    unlit_mul.surface.preserve_specular = false;
    unlit_mul.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
    expect("an Unlit Multiply of 0.5", centre(&unlit_mul, true, 14, 0), 0.2);
    rn::MaterialAsset lit_mul;
    lit_mul.shader = "ParticlesLit";
    lit_mul.particle.surface = rn::SurfaceType::Transparent;
    lit_mul.particle.blend = rn::BlendMode::Multiply;
    lit_mul.particle.preserve_specular = false;
    lit_mul.particle.base_color = {1, 1, 1, 1};
    const double lit15 = centre(&lit_mul, true, 15, 0.5f), lit14 = centre(&lit_mul, true, 14, 0.5f);
    std::printf("    a lit Multiply particle under a flat ambient of 0.5 over the wall at EV100 15: %.4f\n", lit15);
    ok = ok && lit15 > 0.02;
    expect("the same at EV100 14 (the wall doubles, the factor holds)", lit14, 2 * lit15);
    rn::MaterialAsset surface_mul;
    surface_mul.shader = "Lit";
    surface_mul.surface.surface = rn::SurfaceType::Transparent;
    surface_mul.surface.blend = rn::BlendMode::Multiply;
    surface_mul.surface.preserve_specular = false;
    surface_mul.surface.base_color = {1, 1, 1, 1};
    surface_mul.surface.smoothness = 0;
    const double surface15 = centre(&surface_mul, true, 15, 0.5f), surface14 = centre(&surface_mul, true, 14, 0.5f);
    std::printf("    a Lit Multiply under a flat ambient of 0.5 over the wall at EV100 15: %.4f\n", surface15);
    ok = ok && surface15 > 0.02;
    expect("the Lit Multiply at EV100 14 (the wall doubles, the factor holds)", surface14, 2 * surface15);
    rn::MaterialAsset lens;
    lens.shader = "ParticlesUnlit";
    lens.particle.surface = rn::SurfaceType::Transparent;
    lens.particle.preserve_specular = false;
    lens.particle.base_color = {1, 0, 0, 1};
    lens.particle.distortion = true;
    lens.particle.distortion_blend = 1;
    // the low profile (the GL classes) has no distortion: the particle's red at alpha 1, exposed once
    if (renderer.low_profile()) expect("a distortion particle in the low profile, its colour", centre(&lens, true, 14, 0), 2.0);
    else expect("a distortion particle showing the scene behind", centre(&lens, true, 14, 0), 0.4);
    rn::MaterialAsset baked;
    baked.shader = "BakedLit";
    baked.surface.base_color = {1, 1, 1, 1};
    const double baked15 = centre(&baked, false, 15, 0.3f), baked14 = centre(&baked, false, 14, 0.3f);
    std::printf("    Baked Lit under a flat ambient of 0.3 at EV100 15: %.4f\n", baked15);
    ok = ok && baked15 > 0.05;
    expect("Baked Lit at EV100 14", baked14, 2 * baked15);
    JAGE_CHECK(ok && issues.empty());
}

JAGE_TEST(urpshadersgpu, soft_particles_camera_fading_and_distortion_read_the_scene) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    std::vector<std::uint8_t> checker = rn::make_checker(32, 4);
    jage::assets::Image ck;
    ck.width = ck.height = 32; ck.pixels = checker;
    images["spc-checker"] = ck;
    images["bumps"] = [] { jage::assets::Image n; n.width = n.height = 16; n.pixels.resize(16 * 16 * 4); for (std::uint32_t i = 0; i < 16 * 16; ++i) { const float a = static_cast<float>(i % 16) / 16.0f * 6.2831853f; n.pixels[i * 4] = static_cast<std::uint8_t>(128 + 100 * std::sin(a)); n.pixels[i * 4 + 1] = 128; n.pixels[i * 4 + 2] = 230; n.pixels[i * 4 + 3] = 255; } return n; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    // a checker wall behind, a particle quad in front of it
    rn::MaterialAsset wall;
    wall.shader = "Unlit";
    wall.surface.cull = rn::RenderFace::Both;
    wall.textures["_BaseMap"] = "spc-checker";
    const std::uint32_t m_wall = rn::add_material_asset(renderer.materials(), renderer.textures(), "wall", wall, load, issues);
    const std::uint32_t plane = renderer.meshes().add_primitive("wall-plane", rn::make_plane(6, 1));
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("fx-quad", q.vertices, q.indices);
    auto render = [&](const rn::MaterialAsset* particle, float particle_z, rn::RenderSettings s, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, -0.5f}, plane, m_wall, rn::quat_from_euler_degrees(90, 0, 0));  // the plane turned upright, facing +z
        if (particle != nullptr) {
            static int n = 0;
            const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "fx" + std::to_string(n++), *particle, load, issues);
            (void)qs.add(renderer, {0, 0, particle_z}, quad, mat);
        }
        JAGE_CHECK(renderer.render_to_image(qs.world, s, out, error));
    };
    rn::RenderSettings s = small_settings();
    s.requires_depth_texture = true;
    s.requires_opaque_texture = true;
    std::vector<std::uint8_t> scene, hard, softened, fade_near, fade_far, distorted_flat, distorted_bumps;
    render(nullptr, 0, s, scene);
    rn::MaterialAsset smoke;
    smoke.shader = "ParticlesUnlit";
    smoke.particle.surface = rn::SurfaceType::Transparent;
    smoke.particle.preserve_specular = false;
    smoke.particle.base_color = {1, 1, 1, 0.8f};
    render(&smoke, -0.3f, s, hard);
    // SoftParticles: 0.2 in front of the wall with far 1 (1 / (far - near)): the fade is 0.2
    rn::MaterialAsset soft = smoke;
    soft.particle.soft_particles = true;
    soft.particle.soft_particles_near = 0;
    soft.particle.soft_particles_far = 1;
    render(&soft, -0.3f, s, softened);
    // the low profile (the GL classes) has no soft particles and no depth copy: the particle draws hard
    const bool low = renderer.low_profile();
    JAGE_CHECK(renderer.stats().depth_texture != low);
    if (low) JAGE_CHECK(softened == hard);
    else {
        // expected: the wall colour, then the white particle at alpha 0.8 * 0.2 over it
        const std::uint8_t* w = pixel(scene, 64, 32, 32);
        const std::uint8_t* got = pixel(softened, 64, 32, 32);
        const std::uint8_t* h = pixel(hard, 64, 32, 32);
        bool ok = true;
        for (int c = 0; c < 3; ++c) {
            const float wall_lin = srgb_to_linear(w[c]);
            const std::uint8_t expect = linear_to_srgb8(1.0f * 0.16f + wall_lin * 0.84f);
            if (std::abs(static_cast<int>(got[c]) - static_cast<int>(expect)) > 3) ok = false;
        }
        if (!ok) std::printf("    soft: %u %u %u, wall %u %u %u, hard %u %u %u\n", got[0], got[1], got[2], w[0], w[1], w[2], h[0], h[1], h[2]);
        JAGE_CHECK(ok && got[0] < h[0]);
    }
    // Without a depth texture the particle draws at its own opacity.
    rn::RenderSettings no_depth = s;
    no_depth.requires_depth_texture = false;
    std::vector<std::uint8_t> soft_without;
    render(&soft, -0.3f, no_depth, soft_without);
    JAGE_CHECK(soft_without == hard && !renderer.stats().depth_texture);
    // CameraFade: from near 2 to far 6 over the view depth: at 3.7 the fade is (3.7 - 2) / 4
    rn::MaterialAsset fading = smoke;
    fading.particle.camera_fading = true;
    fading.particle.camera_near = 2;
    fading.particle.camera_far = 6;
    render(&fading, 0.3f, s, fade_near);
    {
        const std::uint8_t* w = pixel(scene, 64, 32, 32);
        const std::uint8_t* got = pixel(fade_near, 64, 32, 32);
        const float a = 0.8f * (3.7f - 2) / 4;
        bool ok = true;
        for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(got[c]) - static_cast<int>(linear_to_srgb8(a + srgb_to_linear(w[c]) * (1 - a)))) > 3) ok = false;
        if (!ok) std::printf("    camera fade: %u %u %u\n", got[0], got[1], got[2]);
        JAGE_CHECK(ok);
    }
    // At full distortion blend a flat normal leaves the wall alone even at half opacity.
    rn::RenderSettings full_res = s;
    full_res.opaque_downsampling = 0;
    rn::MaterialAsset lens;
    lens.shader = "ParticlesUnlit";
    lens.particle.surface = rn::SurfaceType::Transparent;
    lens.particle.preserve_specular = false;
    lens.particle.base_color = {1, 0, 0, 0.5f};
    lens.particle.distortion = true;
    lens.particle.distortion_blend = 1;
    render(&lens, 0.3f, full_res, distorted_flat);
    JAGE_CHECK(renderer.stats().opaque_texture != low);
    if (low) {
        // no distortion and no opaque copy: the lens draws as the same particle without the feature
        rn::MaterialAsset flat = lens;
        flat.particle.distortion = false;
        std::vector<std::uint8_t> plain;
        render(&flat, 0.3f, full_res, plain);
        JAGE_CHECK(distorted_flat == plain);
        std::printf("    the low profile has no distortion: its normal map and the downsampled copies are not checked\n");
        JAGE_CHECK(issues.empty());
        return;
    }
    std::size_t differing = 0;
    for (std::size_t i = 0; i < scene.size(); ++i) if (std::abs(static_cast<int>(scene[i]) - static_cast<int>(distorted_flat[i])) > 2) ++differing;
    JAGE_CHECK(differing == 0);
    // with a normal map the scene behind shifts
    lens.textures["_BumpMap"] = "bumps";
    lens.particle.distortion_strength = 4;
    render(&lens, 0.3f, full_res, distorted_bumps);
    differing = 0;
    for (std::size_t i = 0; i < scene.size(); ++i) if (std::abs(static_cast<int>(scene[i]) - static_cast<int>(distorted_bumps[i])) > 8) ++differing;
    JAGE_CHECK(differing > 200);
    // UNORM (204, 153) gives (0.6, 0.2), so strength 5 reads three pixels right and one down.
    auto& tilt = images["tilt"];
    tilt.width = tilt.height = 1;
    tilt.srgb = false;
    tilt.pixels = {204, 153, 226, 255};
    lens.textures["_BumpMap"] = "tilt";
    lens.particle.distortion_strength = 5;
    lens.particle.distortion_blend = 0.75f;
    rn::RenderSettings wide = full_res;
    wide.width = 96;
    std::vector<std::uint8_t> wall_only, shifted;
    render(nullptr, 0, wide, wall_only);
    render(&lens, 0.3f, wide, shifted);
    int worst = 0;
    for (std::uint32_t y = 24; y < 40; ++y) for (std::uint32_t x = 40; x < 56; ++x) {
        const float here = srgb_to_linear(pixel(wall_only, wide.width, x, y)[0]);
        const float there = srgb_to_linear(pixel(wall_only, wide.width, x + 3, y + 1)[0]);
        const float source = 0.25f + 0.75f * there;
        const int expected = linear_to_srgb8((here + source) * 0.5f);
        worst = std::max(worst, std::abs(pixel(shifted, wide.width, x, y)[0] - expected));
    }
    if (worst > 3) std::printf("    distortion by (3,1) pixels off by %d levels\n", worst);
    JAGE_CHECK(worst <= 3);
    lens.particle.distortion_blend = 1;
    // The downsampled copies read the same scene at lower resolution.
    for (const std::uint32_t mode : {1u, 2u, 3u}) {
        rn::RenderSettings d = s;
        d.opaque_downsampling = mode;
        std::vector<std::uint8_t> img;
        lens.textures.erase("_BumpMap");
        render(&lens, 0.3f, d, img);
        // the same picture, blurred: the mean light (linear) of the region the particle covers holds
        float sum = 0, sum_ref = 0;
        for (std::uint32_t y = 20; y < 44; ++y) for (std::uint32_t x = 20; x < 44; ++x) { sum += srgb_to_linear(pixel(img, 64, x, y)[0]); sum_ref += srgb_to_linear(pixel(scene, 64, x, y)[0]); }
        const float ratio = std::fabs(sum - sum_ref) / sum_ref;
        if (ratio >= 0.05f) std::printf("    downsampling %u: mean light off by %.3f\n", mode, static_cast<double>(ratio));
        JAGE_CHECK(ratio < 0.05f);
    }
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, a_soft_particle_fades_from_its_near_distance) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    jage::assets::Image ck;
    ck.width = ck.height = 32; ck.pixels = rn::make_checker(32, 4);
    images["spn-checker"] = ck;
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    rn::MaterialAsset wall;
    wall.shader = "Unlit";
    wall.surface.cull = rn::RenderFace::Both;
    wall.textures["_BaseMap"] = "spn-checker";
    const std::uint32_t m_wall = rn::add_material_asset(renderer.materials(), renderer.textures(), "near-wall", wall, load, issues);
    const std::uint32_t plane = renderer.meshes().add_primitive("near-wall-plane", rn::make_plane(6, 1));
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("near-quad", q.vertices, q.indices);
    rn::RenderSettings s = small_settings();
    s.requires_depth_texture = true;
    auto render = [&](const rn::MaterialAsset* particle, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, -0.5f}, plane, m_wall, rn::quat_from_euler_degrees(90, 0, 0));
        if (particle != nullptr) (void)qs.add(renderer, {0, 0, -0.3f}, quad, rn::add_material_asset(renderer.materials(), renderer.textures(), "near-fx", *particle, load, issues));
        JAGE_CHECK(renderer.render_to_image(qs.world, s, out, error));
    };
    std::vector<std::uint8_t> scene, softened;
    render(nullptr, scene);
    // Near 0.1 and far 0.6 over a gap of 0.2: saturate((0.2 - 0.1) / 0.5) = 0.2, alpha 0.8 * 0.2
    rn::MaterialAsset soft;
    soft.shader = "ParticlesUnlit";
    soft.particle.surface = rn::SurfaceType::Transparent;
    soft.particle.preserve_specular = false;
    soft.particle.base_color = {1, 1, 1, 0.8f};
    soft.particle.soft_particles = true;
    soft.particle.soft_particles_near = 0.1f;
    soft.particle.soft_particles_far = 0.6f;
    render(&soft, softened);
    const std::uint8_t* w = pixel(scene, 64, 32, 32);
    const std::uint8_t* got = pixel(softened, 64, 32, 32);
    // the low profile (the GL classes) has no soft fade: alpha 0.8
    const float alpha = renderer.low_profile() ? 0.8f : 0.16f;
    bool ok = true;
    for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(got[c]) - static_cast<int>(linear_to_srgb8(alpha + srgb_to_linear(w[c]) * (1 - alpha)))) > 3) ok = false;
    if (!ok) std::printf("    near fade: %u %u %u over the wall %u %u %u\n", got[0], got[1], got[2], w[0], w[1], w[2]);
    JAGE_CHECK(ok);
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, complex_lit_clear_coat_adds_its_own_lobe) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const std::uint32_t sphere = renderer.meshes().add_primitive("coat-sphere", rn::make_sphere(1, 48, 24));
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    auto render = [&](const rn::MaterialAsset& a, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        static int n = 0;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "coat" + std::to_string(n++), a, none, issues);
        (void)qs.add(renderer, {0, 0, 0}, sphere, mat);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-30, 20, 0);
        rn::Light* l = qs.world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 2); l->shadows = false;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
    };
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {0.6f, 0.05f, 0.05f, 1};
    lit.surface.smoothness = 0.3f;
    rn::MaterialAsset complex_off = lit;
    complex_off.shader = "ComplexLit";
    rn::MaterialAsset coat = complex_off;
    coat.surface.clear_coat = true;
    coat.surface.clear_coat_mask = 1;
    coat.surface.clear_coat_smoothness = 0.95f;
    std::vector<std::uint8_t> a, b, c;
    render(lit, a);
    render(complex_off, b);
    render(coat, c);
    JAGE_CHECK(a == b);  // Complex Lit without _CLEARCOAT is Lit
    // the coat's sharp lobe: the brightest pixel brighter, and the coat's fresnel at the rim
    auto brightest = [](const std::vector<std::uint8_t>& img) { int best = 0; for (std::size_t i = 0; i < img.size(); i += 4) best = std::max(best, img[i] + img[i + 1] + img[i + 2]); return best; };
    JAGE_CHECK(brightest(c) > brightest(a));
    std::size_t changed = 0;
    for (std::size_t i = 0; i < a.size(); i += 4) if (a[i] != c[i] || a[i + 1] != c[i + 1]) ++changed;
    JAGE_CHECK(changed > 500);
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, terrain_layers_groups_holes_and_the_base_map) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "Terrain Lit")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    const float colors[6][3] = {{0.5f, 0.1f, 0.1f}, {0.1f, 0.5f, 0.1f}, {0.1f, 0.1f, 0.5f}, {0.5f, 0.5f, 0.1f}, {0.1f, 0.5f, 0.5f}, {0.4f, 0.4f, 0.4f}};
    for (int i = 0; i < 6; ++i) images["l" + std::to_string(i)] = solid_image(i == 3 ? 8 : 16, colors[i][0], colors[i][1], colors[i][2], 1);  // layer 3 smaller: resampled into the array
    // control maps: layer 0 on the left half (group 0, channel r), layer 4 on the right half (group 1, channel r)
    auto control = [](bool left) { jage::assets::Image c; c.width = c.height = 16; c.pixels.assign(16 * 16 * 4, 0); for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) if ((x < 8) == left) c.pixels[(y * 16 + x) * 4] = 255; return c; };
    images["c0"] = control(true);
    images["c1"] = control(false);
    images["holes"] = solid_image(4, 0, 0, 0, 1);
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t ground = renderer.meshes().add_primitive("terrain-flat", rn::make_terrain_mesh(4, 4, 8, 0));
    auto render = [&](rn::MaterialAsset a, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 6, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0, 0, 0, 1});  // straight down
        static int n = 0;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "terrain" + std::to_string(n++), a, load, issues);
        (void)qs.add(renderer, {0, 0, 0}, ground, mat);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* l = qs.world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
    };
    rn::MaterialAsset t;
    t.shader = "TerrainLit";
    t.terrain.terrain_size = {4, 4};
    t.terrain.basemap_resolution = 64;
    for (int i = 0; i < 6; ++i) { rn::TerrainLayerProperties l; l.tile_size = {1, 1}; l.smoothness = 0; t.terrain.layers.push_back(l); t.textures["_Splat" + std::to_string(i)] = "l" + std::to_string(i); }
    t.textures["_Control"] = "c0";
    t.textures["_Control1"] = "c1";
    std::vector<std::uint8_t> near_path, base_path, holed;
    render(t, near_path);
    JAGE_CHECK(renderer.stats().basemap_bakes == 1);
    // the bake draws with a record of its own: the layers, never the base map it draws into
    for (const rn::MaterialStore::Basemap& bm : renderer.materials().basemaps()) {
        const auto color_target = sh.device->texture_desc(bm.albedo);
        const auto metal_target = sh.device->texture_desc(bm.metallic);
        JAGE_CHECK(color_target.format == jage::rhi::Format::RGBA8Srgb);
        JAGE_CHECK(metal_target.format == jage::rhi::Format::R8Unorm);
        JAGE_CHECK(metal_target.width == std::max(1u, color_target.width / 4));
        JAGE_CHECK(metal_target.height == std::max(1u, color_target.height / 4));
        const rn::GpuMaterial* src = renderer.materials().record(bm.source);
        JAGE_CHECK(src != nullptr && bm.source != bm.material && src->base_map == 0 && src->metallic_gloss_map == 0 && src->splat_array != 0);
    }
    // left: layer 0's red; right: the second group's layer 4 (cyan): the add pass's layers draw
    const std::uint8_t* left = pixel(near_path, 64, 18, 32);
    const std::uint8_t* right = pixel(near_path, 64, 46, 32);
    JAGE_CHECK(left[0] > left[1] + 20 && left[0] > left[2] + 20);
    JAGE_CHECK(right[1] > right[0] + 20 && right[2] > right[0] + 20);
    // the base map beyond its distance: the baked mix of the same layers
    rn::MaterialAsset far = t;
    far.terrain.basemap_distance = 0;
    render(far, base_path);
    int worst = 0;
    for (const std::uint32_t x : {18u, 46u}) for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(pixel(near_path, 64, x, 32)[c]) - static_cast<int>(pixel(base_path, 64, x, 32)[c])));
    if (worst > 6) std::printf("    base map differs by %d\n", worst);
    JAGE_CHECK(worst <= 6);
    // holes: everything clipped, the clear colour shows
    rn::MaterialAsset h = t;
    h.textures["_TerrainHolesTexture"] = "holes";
    render(h, holed);
    std::size_t lit = 0;
    for (std::size_t i = 0; i < holed.size(); i += 4) if (holed[i] + holed[i + 1] + holed[i + 2] > 0) ++lit;
    JAGE_CHECK(lit == 0);
    for (const std::uint8_t code : {std::uint8_t{127}, std::uint8_t{128}}) {
        const std::string key = "coverage" + std::to_string(code);
        auto& mask = images[key] = images["holes"];
        mask.srgb = false;
        for (std::size_t i = 0; i < mask.pixels.size(); i += 4) mask.pixels[i] = code;
        h.textures["_TerrainHolesTexture"] = key;
        std::vector<std::uint8_t> sample;
        render(h, sample);
        JAGE_CHECK(sample == (code < 128 ? holed : near_path));
    }
    // the arrays: one index per kind, the control maps one layer per group
    const rn::GpuMaterial* rec = renderer.materials().record(renderer.materials().find("terrain0"));
    JAGE_CHECK(rec != nullptr && rec->splat_array != 0 && rec->control_array != 0 && rec->normal_array == 0 && rec->mask_array == 0 && rec->terrain_layer_count == 6 && rec->control_size == 16);
    // six layers take the form that loops over the layer groups
    JAGE_CHECK(rec != nullptr && (rec->variant & rn::kLitTerrainGroups) != 0u);
    // each layer samples with its own textures' states: a point-sampled 2 x 2 checker shows only its two texel values
    images["tlg-checker"] = [] { jage::assets::Image c; c.width = c.height = 2; c.pixels = {255, 255, 255, 255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255}; return c; }();
    images["l0_small"] = solid_image(2, colors[0][0], colors[0][1], colors[0][2], 1);
    images["c_one"] = [] { jage::assets::Image c; c.width = c.height = 4; c.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) c.pixels[p + 1] = 255; return c; }();
    const rn::MaterialTextureImportLoader point_checker = [](const std::string& ref, rn::MaterialTextureImport& imp) {
        if (ref != "tlg-checker") return false;
        imp.sampler.filter = jage::assets::TextureFilter::Point;
        return true;
    };
    auto checker_terrain = [&](std::int32_t sampler_layer, std::vector<std::uint8_t>& out) {
        rn::MaterialAsset c;
        c.shader = "TerrainLit";
        c.terrain.terrain_size = {4, 4};
        for (int i = 0; i < 2; ++i) { rn::TerrainLayerProperties l; l.tile_size = {4, 4}; l.smoothness = 0; l.sampler_layer = sampler_layer; c.terrain.layers.push_back(l); }
        c.textures["_Splat0"] = "l0_small";  // the checker's size: the array resamples no layer
        c.textures["_Splat1"] = "tlg-checker";
        c.textures["_Control"] = "c_one";
        QuadScene qs;
        qs.make_camera({0, 6, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0.5f, 0.5f, 0.5f, 1});
        static int k = 0;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "terrain-checker" + std::to_string(k++), c, load, issues, {}, point_checker);
        const rn::GpuMaterial* r = renderer.materials().record(mat);
        const std::span<const rn::GpuTerrainLayer> ls = renderer.materials().terrain_layers().subspan(r->terrain_layer_first, 2);
        JAGE_CHECK((ls[1].splat_sampler != ls[0].splat_sampler) == (sampler_layer < 0));
        (void)qs.add(renderer, {0, 0, 0}, ground, mat);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* l = qs.world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
    };
    auto blended = [](const std::vector<std::uint8_t>& img) {
        // pixels of the terrain's centre between its darkest and brightest by more than a tenth of the range each way
        int lo = 255, hi = 0;
        for (std::uint32_t y = 18; y < 46; ++y) for (std::uint32_t x = 18; x < 46; ++x) { lo = std::min<int>(lo, pixel(img, 64, x, y)[1]); hi = std::max<int>(hi, pixel(img, 64, x, y)[1]); }
        const int margin = std::max(1, (hi - lo) / 10);
        std::size_t n = 0;
        for (std::uint32_t y = 18; y < 46; ++y) for (std::uint32_t x = 18; x < 46; ++x) { const int q = pixel(img, 64, x, y)[1]; if (q > lo + margin && q < hi - margin) ++n; }
        return n;
    };
    std::vector<std::uint8_t> own, layer_zero;
    checker_terrain(-1, own);
    checker_terrain(0, layer_zero);
    if (blended(own) > 40 || blended(layer_zero) < 300) std::printf("    blended pixels: own %zu, layer 0's %zu\n", blended(own), blended(layer_zero));
    JAGE_CHECK(blended(own) <= 40 && blended(layer_zero) >= 300);
    JAGE_CHECK(issues.empty());
}

// A terrain's base map counts as drawn once a graph has drawn it, not once one has declared it.
JAGE_TEST(urpshadersgpu, a_refused_graph_leaves_the_terrain_base_map_to_the_next_one) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    std::map<std::string, jage::assets::Image> images;
    images["brg-blue"] = solid_image(16, 0.05f, 0.1f, 0.6f, 1);
    images["brg-red"] = solid_image(16, 0.6f, 0.1f, 0.05f, 1);
    images["brg-green"] = solid_image(16, 0.1f, 0.5f, 0.15f, 1);
    jage::assets::Image& halves = images["brg-halves"];
    halves.width = halves.height = 16;
    halves.pixels.assign(16 * 16 * 4, 0);
    for (std::size_t i = 0; i < 16 * 16; ++i) halves.pixels[i * 4 + (i % 16 < 8 ? 0 : 1)] = 255;
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    struct Drawn { std::vector<std::uint8_t> albedo, metallic, image; };
    std::array<Drawn, 2> drawn;
    // both live to the end, so that no base map finds the other renderer's in its memory
    std::array<std::unique_ptr<rn::Renderer>, 2> renderers;
    const rn::RenderSettings settings = small_settings();
    for (const bool refused : {false, true}) {
        std::unique_ptr<rn::Renderer>& slot = renderers[refused ? 1 : 0];
        Drawn& out = drawn[refused ? 1 : 0];
        slot = std::make_unique<rn::Renderer>(*sh.device);
        rn::Renderer& renderer = *slot;
        std::string error;
        if (!renderer.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
        std::vector<std::string> issues;
        const auto terrain = [&](const char* name, const char* left, const char* right) {
            rn::MaterialAsset t;
            t.shader = "TerrainLit";
            t.terrain.terrain_size = {4, 4};
            t.terrain.basemap_resolution = 64;
            t.terrain.basemap_distance = 0;
            for (int i = 0; i < 2; ++i) { rn::TerrainLayerProperties l; l.tile_size = {1, 1}; l.smoothness = 0.4f; l.metallic = 0.5f; t.terrain.layers.push_back(l); }
            t.textures["_Splat0"] = left;
            t.textures["_Splat1"] = right;
            t.textures["_Control"] = "brg-halves";
            return rn::add_material_asset(renderer.materials(), renderer.textures(), name, t, load, issues);
        };
        QuadScene qs;
        qs.make_camera({0, 6, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0, 0, 0, 1});
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* l = qs.world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
        const jage::ecs::Entity ground = qs.add(renderer, {0, 0, 0}, renderer.meshes().add_primitive("terrain-flat", rn::make_terrain_mesh(4, 4, 8, 0)), terrain("blue", "brg-blue", "brg-blue"));
        // the first terrain makes the bake's pipelines, so the next graph declares the second one's bake at once
        JAGE_CHECK(renderer.render_to_image(qs.world, settings, out.image, error) && renderer.stats().basemap_bakes == 1);
        const std::uint32_t split = terrain("split", "brg-red", "brg-green");
        rn::MeshRenderer* mr = qs.world.get<rn::MeshRenderer>(ground);
        mr->material.id = qs.next++;
        renderer.bind_material(mr->material.id, split);
        qs.world.advance_tick();
        const auto base_map = [&renderer, split] { rn::MaterialStore::Basemap found; for (const rn::MaterialStore::Basemap& bm : renderer.materials().basemaps()) if (bm.material == split) found = bm; return found; };
        JAGE_CHECK(base_map().albedo.valid() && base_map().metallic.valid() && !base_map().distance_restored);
        if (refused) {
            rn::test::cache_frame(renderer, qs.world, settings, true);
            JAGE_CHECK(base_map().distance_restored);  // that graph had the bake
        }
        JAGE_CHECK(renderer.render_to_image(qs.world, settings, out.image, error));
        const std::uint32_t bakes = renderer.stats().basemap_bakes;
        JAGE_CHECK(bakes == 1);
        out.albedo = jage::renderer_test::texels(*sh.device, base_map().albedo, 0, 64, 64);
        out.metallic = jage::renderer_test::texels(*sh.device, base_map().metallic, 0, 4, 16);  // one byte a texel, 16 to a row
        std::vector<std::uint8_t> rest;
        JAGE_CHECK(renderer.render_to_image(qs.world, settings, rest, error) && renderer.stats().basemap_bakes == 0 && rest == out.image);
        const auto apart = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t n = a.size() == b.size() ? 0 : std::max(a.size(), b.size()); for (std::size_t i = 0; i < a.size() && a.size() == b.size(); ++i) if (a[i] != b[i]) ++n; return n; };
        std::printf("    %s: %u bakes in the drawn frame, bytes apart: albedo %zu of %zu, metallic %zu of %zu, image %zu of %zu\n", refused ? "after a refused graph" : "never refused", bakes, apart(out.albedo, drawn[0].albedo), out.albedo.size(),
                    apart(out.metallic, drawn[0].metallic), out.metallic.size(), apart(out.image, drawn[0].image), out.image.size());
        JAGE_CHECK(issues.empty());
    }
    // what the refused one is held against is no empty picture
    const std::uint8_t* left = pixel(drawn[0].albedo, 64, 8, 32);
    const std::uint8_t* right = pixel(drawn[0].albedo, 64, 56, 32);
    JAGE_CHECK(left[0] > left[1] + 20 && right[1] > right[0] + 20 && left[3] > 90 && left[3] < 115);
    JAGE_CHECK(drawn[0].metallic.size() == 256 && drawn[0].metallic[0] > 120 && drawn[0].metallic[0] < 136);
    JAGE_CHECK(drawn[1].albedo == drawn[0].albedo);
    JAGE_CHECK(drawn[1].metallic == drawn[0].metallic);
    JAGE_CHECK(drawn[1].image == drawn[0].image);
}

// Texture slots: the base map bake binds its layers and never its targets, and the near, base map and holed draws find their units with no rhi error.
JAGE_TEST(floor, the_terrain_base_map_bakes_and_draws_on_the_texture_slots_classes) {
    struct Refusals { std::mutex mutex; std::vector<std::string> lines; } refusals;
    const auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.subsystem != "rhi" || d.severity < jage::core::Severity::Error) return;
        Refusals& r = *static_cast<Refusals*>(user);
        const std::lock_guard lock(r.mutex);
        r.lines.emplace_back(d.message);
    };
    std::map<std::string, jage::assets::Image> images;
    const float colors[6][3] = {{0.5f, 0.1f, 0.1f}, {0.1f, 0.5f, 0.1f}, {0.1f, 0.1f, 0.5f}, {0.5f, 0.5f, 0.1f}, {0.1f, 0.5f, 0.5f}, {0.4f, 0.4f, 0.4f}};
    for (int i = 0; i < 6; ++i) images["l" + std::to_string(i)] = solid_image(16, colors[i][0], colors[i][1], colors[i][2], 1);
    auto control = [](bool left) { jage::assets::Image c; c.width = c.height = 16; c.pixels.assign(16 * 16 * 4, 0); for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) if ((x < 8) == left) c.pixels[(y * 16 + x) * 4] = 255; return c; };
    images["c0"] = control(true);
    images["c1"] = control(false);
    images["holes"] = solid_image(4, 0, 0, 0, 1);
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    for (const jage::rhi::DeviceClass cls : {jage::rhi::DeviceClass::Gl31, jage::rhi::DeviceClass::Gl30}) {
        const char* name = cls == jage::rhi::DeviceClass::Gl31 ? "gl31" : "gl30";
        std::unique_ptr<jage::rhi::Device> dev = jage::test::create_gles_device(cls, "the terrain base map");
        if (dev == nullptr) return;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::vector<std::string> issues;
        const std::uint32_t ground = renderer.meshes().add_primitive("terrain-flat", rn::make_terrain_mesh(4, 4, 8, 0));
        int n = 0;
        auto render = [&](const rn::MaterialAsset& a, std::vector<std::uint8_t>& out) {
            QuadScene qs;
            qs.make_camera({0, 6, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0, 0, 0, 1});
            const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "terrain" + std::to_string(n++), a, load, issues);
            (void)qs.add(renderer, {0, 0, 0}, ground, mat);
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity sun = qs.world.create(types);
            qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Light* l = qs.world.get<rn::Light>(sun);
            l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
            qs.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
            return mat;
        };
        rn::MaterialAsset t;
        t.shader = "TerrainLit";
        t.terrain.terrain_size = {4, 4};
        t.terrain.basemap_resolution = 64;
        for (int i = 0; i < 6; ++i) { rn::TerrainLayerProperties l; l.tile_size = {1, 1}; l.smoothness = 0; t.terrain.layers.push_back(l); t.textures["_Splat" + std::to_string(i)] = "l" + std::to_string(i); }
        t.textures["_Control"] = "c0";
        t.textures["_Control1"] = "c1";
        rn::MaterialAsset far = t;
        far.terrain.basemap_distance = 0;
        rn::MaterialAsset holed = t;
        holed.textures["_TerrainHolesTexture"] = "holes";
        std::vector<std::uint8_t> near_img, far_img, holed_img;
        jage::core::set_diagnostic_listener(on_diag, &refusals, nullptr);
        (void)render(t, near_img);
        const std::uint32_t bakes = renderer.stats().basemap_bakes;
        const std::uint32_t far_mat = render(far, far_img);
        (void)render(holed, holed_img);
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        JAGE_CHECK(bakes == 1);
        for (const rn::MaterialStore::Basemap& bm : renderer.materials().basemaps()) {
            if (bm.material != far_mat) continue;
            const rn::GpuMaterial* src = renderer.materials().record(bm.source);
            JAGE_CHECK(src != nullptr && src->base_map == 0 && src->metallic_gloss_map == 0 && renderer.materials().window(bm.source) != renderer.materials().window(bm.material));
        }
        int worst = 0;
        for (const std::uint32_t x : {18u, 46u}) for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(pixel(near_img, 64, x, 32)[c]) - static_cast<int>(pixel(far_img, 64, x, 32)[c])));
        std::size_t lit = 0;
        for (std::size_t i = 0; i < holed_img.size(); i += 4) if (holed_img[i] + holed_img[i + 1] + holed_img[i + 2] > 0) ++lit;
        // left: layer 0's red; right: the second group's layer 4 (cyan)
        const std::uint8_t* left = pixel(near_img, 64, 18, 32);
        const std::uint8_t* right = pixel(near_img, 64, 46, 32);
        const bool drawn = left[0] > left[1] + 20 && left[0] > left[2] + 20 && right[1] > right[0] + 20 && right[2] > right[0] + 20;
        const std::lock_guard lock(refusals.mutex);
        std::printf("    %s: near left %u %u %u, right %u %u %u; base map differs by %d, %zu pixels through the holes, %zu rhi errors%s%s\n", name, unsigned{left[0]}, unsigned{left[1]}, unsigned{left[2]}, unsigned{right[0]}, unsigned{right[1]}, unsigned{right[2]}, worst, lit,
                    refusals.lines.size(), refusals.lines.empty() ? "" : ", the first: ", refusals.lines.empty() ? "" : refusals.lines.front().c_str());
        JAGE_CHECK(drawn && worst <= 6 && lit == 0 && refusals.lines.empty() && issues.empty());
        refusals.lines.clear();
    }
}


// ---- values against the closed formulas --------------------------------------------------------
namespace {
// A camera straight down over the origin (65 x 65), a flat ambient and no reflections: a matte pixel is k * diffuse.
struct TopDown {
    QuadScene qs;
    jage::ecs::Entity environment;
    explicit TopDown(const sc::Color& ambient) {
        qs.make_camera({0, 4, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0.25f, 0.25f, 0.25f, 1});
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = qs.world.create(types);
        environment = e;
        rn::Environment* env = qs.world.get<rn::Environment>(e);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = ambient;
        env->reflection_intensity = 0;  // no specular from the environment
        qs.world.advance_tick();
    }
};
rn::RenderSettings center_settings() { rn::RenderSettings s = small_settings(); s.width = 65; s.height = 65; return s; }
const std::uint8_t* centre(const std::vector<std::uint8_t>& img) { return pixel(img, 65, 32, 32); }
bool close_to(const std::uint8_t* px, const float expect[3], int tolerance, const char* what) {
    bool ok = true;
    for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(px[c]) - static_cast<int>(linear_to_srgb8(expect[c]))) > tolerance) ok = false;
    if (!ok) std::printf("    %s: %u %u %u, expected %u %u %u\n", what, px[0], px[1], px[2], linear_to_srgb8(expect[0]), linear_to_srgb8(expect[1]), linear_to_srgb8(expect[2]));
    return ok;
}
float quantised(float linear) { return srgb_to_linear(linear_to_srgb8(linear)); }  // a colour through an sRGB8 texture
// The light and the view along the normal give the peak of the GGX distribution.
float direct_specular(float roughness, float roughness2) {
    return 1.0f / (roughness2 * (roughness * 4.0f + 2.0f));
}
}  // namespace

JAGE_TEST(urpshadersgpu, unlit_and_particle_alpha_blends_without_preserve_specular) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("alpha-quad", q.vertices, q.indices);
    const float bg = 0.25f, src[3] = {0.5f, 0.25f, 1}, a = 0.5f;
    // Shaders without _BlendModePreserveSpecular use plain alpha whatever the field says.
    for (const char* shader : {"Unlit", "ParticlesUnlit", "ParticlesSimpleLit"}) {
        rn::MaterialAsset m;
        m.shader = shader;
        if (m.family() == rn::MaterialFamily::Surface) { m.surface.surface = rn::SurfaceType::Transparent; m.surface.base_color = {src[0], src[1], src[2], a}; m.surface.preserve_specular = true; }
        else { m.particle.surface = rn::SurfaceType::Transparent; m.particle.base_color = {src[0], src[1], src[2], a}; m.particle.preserve_specular = true; }
        JAGE_CHECK((m.record().flags & rn::kAlphaPremultiply) == 0 && rn::unpack_render_state(m.record().render_state).src_color == jage::rhi::BlendFactor::SrcAlpha);
        if (std::string_view(shader) == "ParticlesSimpleLit") continue;  // lit: its colour is not the base colour
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {bg, bg, bg, 1});
        (void)qs.add(renderer, {0, 0, 0}, mesh, rn::add_material_asset(renderer.materials(), renderer.textures(), std::string("alpha-") + shader, m, none, issues));
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), img, error));
        const float expect[3] = {src[0] * a + bg * (1 - a), src[1] * a + bg * (1 - a), src[2] * a + bg * (1 - a)};
        JAGE_CHECK(close_to(pixel(img, 64, 32, 32), expect, 2, shader));
    }
    // Lit and Particles Lit keep it: One OneMinusSrcAlpha with the diffuse premultiplied in the shader
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.surface = rn::SurfaceType::Transparent;
    JAGE_CHECK((lit.record().flags & rn::kAlphaPremultiply) != 0);
    rn::MaterialAsset plit;
    plit.shader = "ParticlesLit";
    plit.particle.surface = rn::SurfaceType::Transparent;
    JAGE_CHECK((plit.record().flags & rn::kAlphaPremultiply) != 0);
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshaders, particle_fade_ranges_need_positive_width_and_distortion_keeps_signed_pixels) {
    rn::MaterialAsset m;
    m.shader = "ParticlesUnlit";
    auto& p = m.particle;
    p.surface = rn::SurfaceType::Transparent;
    p.soft_particles = p.camera_fading = p.distortion = true;
    p.soft_particles_near = p.soft_particles_far = 1;
    p.camera_near = 4;
    p.camera_far = 2;
    p.distortion_strength = -3.5f;
    const auto record = m.record();
    JAGE_CHECK((record.flags & (rn::kSoftParticles | rn::kCameraFading)) == 0);
    JAGE_CHECK(near(record.distortion_strength_scaled, -3.5f));
}

// Particle fades, colour modes and low-profile variants
namespace {
// A camera 4 in front of an Unlit wall at z = -0.5 of one colour, a 2 x 2 particle quad 0.2 in front of it, a flat white ambient.
struct WallFades {
    static constexpr std::uint32_t kNone = 0xFFFFFFFFu;
    static constexpr float kWall[3] = {0.6f, 0.4f, 0.2f};
    rn::Renderer* renderer = nullptr;
    std::vector<std::string> issues;
    std::string error;
    std::uint32_t wall = 0, plane = 0;
    inline static int serial = 0;  // the keys of every rig on the shared renderer differ
    bool start() {
        Shared& sh = shared();
        if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return false;
        renderer = &sh.renderer();
        rn::MaterialAsset w;
        w.shader = "Unlit";
        w.surface.cull = rn::RenderFace::Both;
        w.surface.base_color = {kWall[0], kWall[1], kWall[2], 1};
        wall = add(w);
        plane = renderer->meshes().add_primitive("fades-wall", rn::make_plane(6, 1));
        return true;
    }
    std::uint32_t add(const rn::MaterialAsset& a) {
        const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
        return rn::add_material_asset(renderer->materials(), renderer->textures(), "fades" + std::to_string(serial++), a, none, issues);
    }
    // the frame with the material `particle` on the quad (kNone: the wall alone), the quad's vertex colour `color`
    std::vector<std::uint8_t> render(std::uint32_t particle, const float* color = nullptr) {
        static const float white[4] = {1, 1, 1, 1}, full[4] = {0, 0, 1, 1};
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity e = qs.world.create(types);
        rn::Environment* env = qs.world.get<rn::Environment>(e);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {1, 1, 1, 1};
        env->reflection_intensity = 0;
        qs.world.advance_tick();
        (void)qs.add(*renderer, {0, 0, -0.5f}, plane, wall, rn::quat_from_euler_degrees(90, 0, 0));
        if (particle != kNone) {
            const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, color != nullptr ? color : white);
            (void)qs.add(*renderer, {0, 0, -0.3f}, renderer->meshes().add_vertices("fades-quad" + std::to_string(serial++), q.vertices, q.indices), particle);
        }
        rn::RenderSettings s = small_settings();
        s.requires_depth_texture = true;
        std::vector<std::uint8_t> out;
        JAGE_CHECK(renderer->render_to_image(qs.world, s, out, error));
        return out;
    }
};
// the wall's pixel at the centre in linear light
std::array<float, 3> wall_light(const std::vector<std::uint8_t>& scene) {
    const std::uint8_t* px = pixel(scene, 64, 32, 32);
    return {srgb_to_linear(px[0]), srgb_to_linear(px[1]), srgb_to_linear(px[2])};
}
// a Multiply particle of colour c and alpha a; fade_kind 0: soft fade, 1: camera fade, both 0.25 in the rig
rn::MaterialAsset multiply_particle(float c, float a, int fade_kind) {
    rn::MaterialAsset m;
    m.shader = "ParticlesUnlit";
    m.particle.surface = rn::SurfaceType::Transparent;
    m.particle.blend = rn::BlendMode::Multiply;
    m.particle.base_color = {c, c, c, a};
    if (fade_kind == 0) { m.particle.soft_particles = true; m.particle.soft_particles_near = 0; m.particle.soft_particles_far = 0.8f; }
    if (fade_kind == 1) { m.particle.camera_fading = true; m.particle.camera_near = 3.3f; m.particle.camera_far = 7.3f; }
    return m;
}
}  // namespace

JAGE_TEST(urpshadersgpu, the_soft_fade_takes_a_modulating_particle_to_white_by_the_faded_alpha) {
    WallFades f;
    if (!f.start()) return;
    const float c = 0.3f, a = 0.8f, fade = 0.25f;
    const std::array<float, 3> wall = wall_light(f.render(WallFades::kNone));
    const std::vector<std::uint8_t> plain = f.render(f.add(multiply_particle(c, a, -1)));
    const float modulated = 1 - (1 - c) * a;
    const float plain_expect[3] = {wall[0] * modulated, wall[1] * modulated, wall[2] * modulated};
    JAGE_CHECK(close_to(pixel(plain, 64, 32, 32), plain_expect, 2, "modulate without a fade"));
    const std::vector<std::uint8_t> soft = f.render(f.add(multiply_particle(c, a, 0)));
    // The low profile has no depth copy, so enabling soft particles leaves the picture unchanged.
    const bool low = f.renderer->low_profile();
    JAGE_CHECK(f.renderer->stats().depth_texture != low);
    const float faded = 1 - (1 - c) * a * (low ? 1.0f : fade);
    const float expect[3] = {wall[0] * faded, wall[1] * faded, wall[2] * faded};
    JAGE_CHECK(close_to(pixel(soft, 64, 32, 32), expect, 2, "modulate under the soft fade"));
    JAGE_CHECK(f.issues.empty());
}

JAGE_TEST(urpshadersgpu, multiply_applies_the_camera_and_surface_fades_once_each) {
    WallFades f;
    if (!f.start()) return;
    const float c = 0.3f, a = 0.8f;
    const std::array<float, 3> wall = wall_light(f.render(WallFades::kNone));
    rn::MaterialAsset m = multiply_particle(c, a, 1);
    for (const bool soft : {false, true}) {
        m.particle.soft_particles = soft;
        m.particle.soft_particles_far = 0.8f;
        const auto frame = f.render(f.add(m));
        const float fade = 0.25f * (soft && !f.renderer->low_profile() ? 0.25f : 1.0f);
        const float multiplier = 1 - (1 - c) * a * fade;
        const float expect[3] = {wall[0] * multiplier, wall[1] * multiplier, wall[2] * multiplier};
        JAGE_CHECK(close_to(pixel(frame, 64, 32, 32), expect, 2, "modulate under camera and surface fades"));
    }
    JAGE_CHECK(f.issues.empty());
}

JAGE_TEST(urpshadersgpu, a_premultiplied_particle_fades_its_whole_colour_under_each_fade) {
    WallFades f;
    if (!f.start()) return;
    // The visible share of the lit particle scales linearly with either fade.
    const float a = 0.8f, fade = 0.25f;
    const float colour[4] = {0.9f, 0.7f, 0.5f, 1};
    rn::MaterialAsset lit;
    lit.shader = "ParticlesLit";
    lit.particle.surface = rn::SurfaceType::Transparent;
    lit.particle.base_color = {1, 1, 1, a};
    lit.particle.smoothness = 0;
    JAGE_CHECK((lit.record().flags & rn::kAlphaPremultiply) != 0);
    const std::array<float, 3> wall = wall_light(f.render(WallFades::kNone));
    const std::vector<std::uint8_t> plain = f.render(f.add(lit), colour);
    // what the premultiplied particle lights up to, a rgb times the light, from the frame without a fade: it adds to the wall under 1 - a
    const std::uint8_t* p0 = pixel(plain, 64, 32, 32);
    float lit_part[3];
    for (int ch = 0; ch < 3; ++ch) lit_part[ch] = srgb_to_linear(p0[ch]) - wall[static_cast<std::size_t>(ch)] * (1 - a);
    JAGE_CHECK(lit_part[0] > 0.1f && lit_part[1] > 0.1f && lit_part[2] > 0.05f);
    rn::MaterialAsset soft = lit;
    soft.particle.soft_particles = true;
    soft.particle.soft_particles_near = 0;
    soft.particle.soft_particles_far = 0.8f;
    rn::MaterialAsset camera = lit;
    camera.particle.camera_fading = true;
    camera.particle.camera_near = 3.3f;
    camera.particle.camera_far = 7.3f;
    const std::vector<std::uint8_t> soft_frame = f.render(f.add(soft), colour);
    // the low profile (the GL classes) has no soft fade and no depth copy: the frame without a fade
    const bool low = f.renderer->low_profile();
    JAGE_CHECK(f.renderer->stats().depth_texture != low);
    const std::vector<std::uint8_t> camera_frame = f.render(f.add(camera), colour);
    float expect[3];
    for (int ch = 0; ch < 3; ++ch) expect[ch] = lit_part[ch] * fade + wall[static_cast<std::size_t>(ch)] * (1 - a * fade);
    JAGE_CHECK(low ? soft_frame == plain : close_to(pixel(soft_frame, 64, 32, 32), expect, 3, "premultiply under the soft fade"));
    JAGE_CHECK(close_to(pixel(camera_frame, 64, 32, 32), expect, 3, "premultiply under the camera fade"));
    JAGE_CHECK(f.issues.empty());
}

JAGE_TEST(urpshadersgpu, an_already_premultiplied_particle_fades_its_emission_and_colour_together) {
    WallFades f;
    if (!f.start()) return;
    rn::MaterialAsset m = multiply_particle(0.2f, 0.5f, 1);
    m.particle.blend = rn::BlendMode::Premultiply;
    m.particle.emission_color = {0.4f, 0.2f, 0, 1};
    const auto wall = wall_light(f.render(WallFades::kNone));
    const auto frame = f.render(f.add(m));
    const float expect[3] = {0.6f * 0.25f + wall[0] * 0.875f, 0.4f * 0.25f + wall[1] * 0.875f, 0.2f * 0.25f + wall[2] * 0.875f};
    JAGE_CHECK(close_to(pixel(frame, 64, 32, 32), expect, 2, "premultiplied input and emission"));
    JAGE_CHECK(f.issues.empty());
}

JAGE_TEST(urpshadersgpu, the_colour_mode_uses_three_bits_independent_of_other_features) {
    WallFades f;
    if (!f.start()) return;
    rn::MaterialAsset m;
    m.shader = "ParticlesUnlit";
    m.particle.color_mode = rn::ParticleColorMode::Additive;
    m.particle.base_color = {0.3f, 0.2f, 0.1f, 1};
    const std::uint32_t plain = f.add(m);
    rn::GpuMaterial record = *f.renderer->materials().record(plain);
    JAGE_CHECK(record.features == static_cast<std::uint32_t>(rn::ParticleColorMode::Additive));
    record.features |= rn::GpuMaterial::kFeatureKeepBackNormals | rn::GpuMaterial::kFeatureMotionReactive;
    const std::uint32_t extra = f.renderer->materials().add("fades-features", record, "ParticlesUnlit", false, false);
    const float particle[4] = {0.2f, 0.3f, 0.4f, 1};
    const std::vector<std::uint8_t> a = f.render(plain, particle), b = f.render(extra, particle);
    const float expect[3] = {0.3f + 51.0f / 255, 0.2f + 77.0f / 255, 0.1f + 102.0f / 255};
    JAGE_CHECK(close_to(pixel(a, 64, 32, 32), expect, 2, "additive"));
    JAGE_CHECK(close_to(pixel(b, 64, 32, 32), expect, 2, "additive with bits 3 and 4 set"));
    JAGE_CHECK(f.issues.empty());
}

JAGE_TEST(urpshadersgpu, particle_highlights_follow_the_width_of_the_specular_lobe) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "particle highlights")) return;
    rn::Renderer& renderer = sh.renderer();
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const auto q = rn::make_particle_quad({}, 2, 2, full, full, 0, white);
    const auto mesh = renderer.meshes().add_vertices("particle-width", q.vertices, q.indices);
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    struct Sample { float smoothness, offset; };
    for (const Sample sample : {Sample{0, 2}, Sample{0.5f, 1}, Sample{1, 0.03f}}) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        auto* env = qs.world.get<rn::Environment>(qs.world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0, 0, 0, 1};
        env->reflection_intensity = 0;
        rn::MaterialAsset m;
        m.shader = "ParticlesSimpleLit";
        m.particle.base_color = {0, 0, 0, 1};
        m.particle.specular_highlights = true;
        m.particle.smoothness = sample.smoothness;
        const auto key = "particle-width-" + std::to_string(sample.smoothness);
        (void)qs.add(renderer, {}, mesh, rn::add_material_asset(renderer.materials(), renderer.textures(), key, m, none, issues));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const auto e = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(e)->position = {sample.offset, 0, 2};
        auto* light = qs.world.get<rn::Light>(e);
        light->kind = rn::LightKind::Point;
        rn::set_reference_intensity(*light, 3);
        light->range = 10;
        light->shadows = false;
        qs.world.advance_tick();
        std::string error;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, center_settings(), img, error));
        // At the centre the view is normal to the quad, so the half angle is half the light angle.
        const double x = static_cast<double>(sample.offset), d2 = x * x + 4, window = 1 - (d2 / 100) * (d2 / 100);
        const double nl = std::cos(std::atan(x / 2)), nh = std::cos(std::atan(x / 2) / 2);
        const double rough = 1 - static_cast<double>(sample.smoothness), alpha = std::max(rough * rough, 1.0 / 128);
        const float value = static_cast<float>(3 * nl * window * window / d2 * std::pow(nh, 2 / (alpha * alpha) - 2));
        const float expect[3] = {value, value, value};
        JAGE_CHECK(close_to(centre(img), expect, 2, key.c_str()));
    }
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, the_low_profile_terrain_reads_no_mask_maps_and_still_blends_by_height) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "Terrain Lit")) return;
    if (!rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    const std::string previous_profile = jage::shaders::default_profile();
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous_profile};
    std::map<std::string, jage::assets::Image> images;
    images["red"] = solid_image(8, 0.6f, 0.1f, 0.1f, 1);
    images["green"] = solid_image(8, 0.1f, 0.6f, 0.1f, 1);
    images["control"] = [] { jage::assets::Image c; c.width = c.height = 8; c.pixels.assign(8 * 8 * 4, 0); for (std::size_t p = 0; p < c.pixels.size(); p += 4) { c.pixels[p] = 128; c.pixels[p + 1] = 128; } return c; }();
    // mask maps of metallic 1, occlusion 1, smoothness 1 and a raw height of 1 and 0
    auto mask = [](std::uint8_t height) { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) { i.pixels[p] = 255; i.pixels[p + 1] = 255; i.pixels[p + 2] = height; i.pixels[p + 3] = 255; } return i; };
    images["mask_up"] = mask(255);
    images["mask_down"] = mask(0);
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    // Levels 0.5 and 0.75 through the remap alone (layer 1 holds two thirds), 1 and 0.5 through the mask maps (layer 0 wins)
    auto terrain = [](bool masks, bool height_blend) {
        rn::MaterialAsset t;
        t.shader = "TerrainLit";
        t.terrain.terrain_size = {6, 6};
        t.terrain.basemap_resolution = 32;
        t.terrain.enable_height_blend = height_blend;
        t.terrain.height_transition = 0.05f;
        for (int i = 0; i < 2; ++i) { rn::TerrainLayerProperties l; l.tile_size = {1, 1}; l.smoothness = 0; t.terrain.layers.push_back(l); t.textures["_Splat" + std::to_string(i)] = i == 0 ? "red" : "green"; }
        t.terrain.layers[1].mask_map_remap_min = {0, 0, 0.5f, 0};
        t.terrain.layers[1].mask_map_remap_max = {1, 1, 1, 1};
        t.textures["_Control"] = "control";
        if (masks) { t.textures["_Mask0"] = "mask_up"; t.textures["_Mask1"] = "mask_down"; }
        return t;
    };
    struct Frames { std::vector<std::uint8_t> with_masks, without_masks, flat; };
    auto run = [&](bool low_profile) {
        jage::shaders::set_default_profile(low_profile ? "low" : "");
        rn::Renderer& renderer = sh.renderer(low_profile ? "low" : "");
        std::string error;
        std::vector<std::string> issues;
        const std::uint32_t ground = renderer.meshes().add_primitive("terrain-profile", rn::make_terrain_mesh(6, 6, 8, 0));
        int n = 0;
        auto draw = [&](const rn::MaterialAsset& t, std::vector<std::uint8_t>& out) {
            TopDown td({1, 1, 1, 1});
            (void)td.qs.add(renderer, {0, 0, 0}, ground, rn::add_material_asset(renderer.materials(), renderer.textures(), "tp" + std::to_string(n++), t, load, issues));
            JAGE_CHECK(renderer.render_to_image(td.qs.world, center_settings(), out, error));
        };
        Frames fr;
        draw(terrain(true, true), fr.with_masks);
        draw(terrain(false, true), fr.without_masks);
        draw(terrain(false, false), fr.flat);
        JAGE_CHECK(issues.empty());
        return fr;
    };
    const Frames sw = run(true);
    const Frames desktop = run(false);
    // the low profile draws the terrain with mask maps as the one without them, and its height blend runs on the remapped 0.5
    JAGE_CHECK(jage::rhi::compare_reference(sw.with_masks, sw.without_masks, 1) == 0);
    const std::uint8_t* even = centre(sw.flat);
    JAGE_CHECK(std::abs(static_cast<int>(even[0]) - static_cast<int>(even[1])) <= 3);
    // Layer 0 gives way by the step of 0.25 between the levels: shares 0.25 and 0.5 of 0.75, against 0.5 and 0.5
    const auto stepped = [&](const Frames& f) {
        const float red = srgb_to_linear(centre(f.without_masks)[0]) / srgb_to_linear(centre(f.flat)[0]), green = srgb_to_linear(centre(f.without_masks)[1]) / srgb_to_linear(centre(f.flat)[1]);
        const float low = (0.6f / 3 + 0.1f * 2 / 3) / 0.35f, high = (0.1f / 3 + 0.6f * 2 / 3) / 0.35f;
        std::printf("    two levels: red %.3f of the even blend, expected %.3f, green %.3f, expected %.3f\n", static_cast<double>(red), static_cast<double>(low), static_cast<double>(green), static_cast<double>(high));
        return std::abs(red - low) < 0.03f && std::abs(green - high) < 0.03f;
    };
    JAGE_CHECK(stepped(sw));
    // a device of the low profile alone (the GL classes) has no desktop form to hold
    if (sh.renderer("").low_profile()) { std::printf("    the desktop profile does not run on this device: its mask maps are not checked\n"); return; }
    // the desktop profile reads them: metallic 1 takes the diffuse, the raw heights favour layer 0 against the remapped ones
    JAGE_CHECK(jage::rhi::compare_reference(desktop.with_masks, desktop.without_masks, 4) != 0);
    JAGE_CHECK(centre(desktop.with_masks)[0] + centre(desktop.with_masks)[1] + centre(desktop.with_masks)[2] < 12);
    JAGE_CHECK(stepped(desktop));
}

JAGE_TEST(urpshadersgpu, the_low_profile_particles_read_neither_camera_texture_in_a_frame_with_the_copies) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    if (!rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    const std::string previous_profile = jage::shaders::default_profile();
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous_profile};
    std::map<std::string, jage::assets::Image> images;
    jage::assets::Image ck;
    ck.width = ck.height = 32; ck.pixels = rn::make_checker(32, 4);
    images["spp-checker"] = ck;
    images["reflection"] = solid_image(4, 0.8f, 0.8f, 0.8f, 1);
    images["bumps"] = [] { jage::assets::Image n; n.width = n.height = 16; n.pixels.resize(16 * 16 * 4); for (std::uint32_t i = 0; i < 16 * 16; ++i) { const float a = static_cast<float>(i % 16) / 16.0f * 6.2831853f; n.pixels[i * 4] = static_cast<std::uint8_t>(128 + 100 * std::sin(a)); n.pixels[i * 4 + 1] = 128; n.pixels[i * 4 + 2] = 230; n.pixels[i * 4 + 3] = 255; } return n; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    struct Frames { std::vector<std::uint8_t> off, on; bool copies = false; };
    // a checker wall, a soft particle and a distorting one in front of it, and a glass graph quad at the top, which asks for both copies in every profile
    auto run = [&](bool low_profile) {
        jage::shaders::set_default_profile(low_profile ? "low" : "");
        rn::Renderer& renderer = sh.renderer(low_profile ? "low" : "");
        std::string error;
        std::vector<std::string> issues;
        auto add = [&](const char* key, const rn::MaterialAsset& a) { return rn::add_material_asset(renderer.materials(), renderer.textures(), key, a, load, issues); };
        rn::MaterialAsset wall;
        wall.shader = "Unlit";
        wall.surface.cull = rn::RenderFace::Both;
        wall.textures["_BaseMap"] = "spp-checker";
        const std::uint32_t m_wall = add("wall", wall);
        const std::uint32_t m_glass = rn::test::add_graph_fixture(renderer, "glass", "glass", issues);
        const std::uint32_t plane = renderer.meshes().add_primitive("copies-wall", rn::make_plane(6, 1));
        const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
        auto quad = [&](const char* key, const sc::Vec3& centre, float size) { const rn::ParticleQuad q = rn::make_particle_quad(centre, size, size, full, full, 0, white); return renderer.meshes().add_vertices(key, q.vertices, q.indices); };
        const std::uint32_t soft_quad = quad("copies-soft", {-0.8f, 0, -0.3f}, 1.4f), lens_quad = quad("copies-lens", {0.8f, 0, -0.3f}, 1.4f), glass_quad = quad("copies-glass", {0, 1.3f, -0.2f}, 0.5f);
        rn::RenderSettings s = low_profile ? rn::test_scene_settings("low") : rn::RenderSettings{};
        s.width = 64; s.height = 64; s.msaa = 1; s.shadows = false;
        s.requires_depth_texture = true;
        s.requires_opaque_texture = true;
        s.opaque_downsampling = 0;
        Frames fr;
        for (const bool features : {false, true}) {
            rn::MaterialAsset soft;
            soft.shader = "ParticlesUnlit";
            soft.particle.surface = rn::SurfaceType::Transparent;
            soft.particle.preserve_specular = false;
            soft.particle.base_color = {1, 1, 1, 0.8f};
            soft.particle.soft_particles = features;
            soft.particle.soft_particles_near = 0;
            soft.particle.soft_particles_far = 1;
            rn::MaterialAsset lens;
            lens.shader = "ParticlesUnlit";
            lens.particle.surface = rn::SurfaceType::Transparent;
            lens.particle.preserve_specular = false;
            lens.particle.base_color = {1, 0, 0, 0.5f};
            lens.particle.distortion = features;
            lens.particle.distortion_blend = 0.5f;
            lens.particle.distortion_strength = 4;
            lens.textures["_BumpMap"] = "bumps";
            QuadScene qs;
            qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
            (void)qs.add(renderer, {0, 0, -0.5f}, plane, m_wall, rn::quat_from_euler_degrees(90, 0, 0));
            (void)qs.add(renderer, {0, 0, 0}, soft_quad, add(features ? "soft-on" : "soft-off", soft));
            (void)qs.add(renderer, {0, 0, 0}, lens_quad, add(features ? "lens-on" : "lens-off", lens));
            (void)qs.add(renderer, {0, 0, 0}, glass_quad, m_glass);
            JAGE_CHECK(renderer.render_to_image(qs.world, s, features ? fr.on : fr.off, error));
            fr.copies = renderer.stats().depth_texture && renderer.stats().opaque_texture;
            JAGE_CHECK(fr.copies);
        }
        JAGE_CHECK(issues.empty());
        return fr;
    };
    const Frames sw = run(true);
    const Frames desktop = run(false);
    // the low profile's frame has both copies and the particles draw as the same materials without the features
    JAGE_CHECK(jage::rhi::compare_reference(sw.on, sw.off, 0) == 0);
    if (sh.renderer("").low_profile()) { std::printf("    the desktop profile does not run on this device: its soft fade and distortion are not checked\n"); return; }
    // the desktop's draw them differently in each particle's region: the soft fade on the left, the distortion on the right
    auto differing = [&](std::uint32_t x0, std::uint32_t x1) {
        std::size_t n = 0;
        for (std::uint32_t y = 22; y < 42; ++y) for (std::uint32_t x = x0; x < x1; ++x) for (int c = 0; c < 3; ++c) if (std::abs(static_cast<int>(pixel(desktop.on, 64, x, y)[c]) - static_cast<int>(pixel(desktop.off, 64, x, y)[c])) > 8) ++n;
        return n;
    };
    JAGE_CHECK(differing(3, 28) > 100 && differing(36, 61) > 100);
}

JAGE_TEST(urpshadersgpu, lit_values_detail_modulate_premultiply_parallax_and_simple_lit_alpha) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["white"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); return i; }();
    images["lv-half"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 128); return i; }();
    images["lv-clear"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); for (std::size_t p = 3; p < 64; p += 4) i.pixels[p] = 51; return i; }();  // alpha 0.2
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    jage::assets::MeshPrimitive along = rn::make_plane(6, 1);
    along.tangents.assign(along.positions.size(), jage::assets::Vec4{1, 0, 0, 1});  // u runs along x, the bitangent up the image
    const std::uint32_t plane = renderer.meshes().add_primitive("value-plane", along);
    int n = 0;
    auto render = [&](const rn::MaterialAsset& m, std::vector<std::uint8_t>& out) {
        TopDown td({1, 1, 1, 1});
        (void)td.qs.add(renderer, {0, 0, 0}, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "value" + std::to_string(n++), m, load, issues));
        JAGE_CHECK(renderer.render_to_image(td.qs.world, center_settings(), out, error));
    };
    // k: the flat ambient's light on a matte Lit (smoothness 0, no reflections): pixel = k * 0.96 * albedo
    rn::MaterialAsset ref;
    ref.shader = "Lit";
    ref.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
    ref.surface.smoothness = 0;
    std::vector<std::uint8_t> img;
    render(ref, img);
    const float k = srgb_to_linear(centre(img)[0]) / (0.5f * 0.96f);
    JAGE_CHECK(k > 0.2f);
    // Towards white by alpha, then the detail albedo (_DETAIL_MULX2 of white: 2): albedo 0.5 at alpha 0.5 -> 0.75 -> 1.5, multiplied onto the clear colour
    rn::MaterialAsset mul = ref;
    mul.surface.surface = rn::SurfaceType::Transparent;
    mul.surface.blend = rn::BlendMode::Multiply;
    mul.surface.base_color = {0.5f, 0.5f, 0.5f, 0.5f};
    mul.textures["_DetailAlbedoMap"] = "white";
    render(mul, img);
    {
        const float v = 0.25f * k * 0.96f * 1.5f;
        const float expect[3] = {v, v, v};
        JAGE_CHECK(close_to(centre(img), expect, 2, "multiply with detail"));
    }
    // _ALPHAPREMULTIPLY_ON: the diffuse times alpha, One OneMinusSrcAlpha over the clear colour
    rn::MaterialAsset glass = ref;
    glass.surface.surface = rn::SurfaceType::Transparent;
    glass.surface.base_color = {0.8f, 0.4f, 0.2f, 0.4f};
    render(glass, img);
    {
        float expect[3];
        const float albedo[3] = {0.8f, 0.4f, 0.2f};
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * albedo[c] * 0.4f + 0.25f * 0.6f;
        JAGE_CHECK(close_to(centre(img), expect, 2, "preserve specular"));
    }
    // A masked detail scales the signed distance from middle grey.
    rn::MaterialAsset scaled = ref;
    scaled.surface.detail_albedo_scale = 1.5f;
    scaled.textures["_DetailAlbedoMap"] = "lv-half";
    render(scaled, img);
    {
        const float d = 128.0f / 255.0f, f = 1 + (d - 0.5f) * 3;
        const float expect[3] = {k * 0.96f * 0.5f * f, k * 0.96f * 0.5f * f, k * 0.96f * 0.5f * f};
        JAGE_CHECK(close_to(centre(img), expect, 2, "detail scaled"));
    }
    images["lv-split"] = images["white"];
    auto& split = images["lv-split"];
    split.srgb = false;
    for (std::size_t i = 0; i < split.pixels.size(); i += 4) {
        split.pixels[i] = 0;
        split.pixels[i + 1] = 128;
    }
    scaled.textures["_DetailAlbedoMap"] = "lv-split";
    scaled.surface.detail_albedo_scale = 2;
    scaled.surface.emission_color = {0.25f, 0, 0, 1};
    jage::assets::ImpostorPart part;
    part.mesh = rn::make_plane(6, 1);
    part.surface.detail = part.surface.detail_scaled = true;
    part.surface.detail_albedo_map = split;
    part.surface.detail_albedo_scale = scaled.surface.detail_albedo_scale;
    for (const bool masked : {false, true}) {
        if (masked) scaled.textures["_DetailMask"] = "lv-clear";
        if (masked) part.surface.detail_mask = images["lv-clear"];
        std::vector<jage::assets::SurfaceSample> samples;
        jage::assets::sample_surface(part, 10, samples);
        JAGE_CHECK(!samples.empty());
        render(scaled, img);
        const float weight = masked ? 0.2f : 1.0f;
        float expected[3];
        for (int c = 0; c < 3; ++c) {
            const float d = static_cast<float>(split.pixels[static_cast<std::size_t>(c)]) / 255;
            const float gain = std::max(0.0f, 1 + weight * 4 * (d - 0.5f));
            if (!samples.empty()) JAGE_CHECK(near(samples.front().albedo[c], gain));
            expected[c] = k * 0.96f * 0.5f * gain + (c == 0 ? 0.25f : 0.0f);
        }
        std::printf("    detail mask %.2f red %u, expected %u with emission\n", static_cast<double>(weight), centre(img)[0], linear_to_srgb8(expected[0]));
        JAGE_CHECK(close_to(centre(img), expected, 2, "masked contrast"));
    }
    // parallax: a height of 0.5 offsets by nothing (h * amplitude - amplitude / 2), whatever the view
    rn::MaterialAsset plain = ref;
    plain.textures["_BaseMap"] = "lv-checker";
    images["lv-checker"] = [] { jage::assets::Image i; i.width = i.height = 32; i.pixels = rn::make_checker(32, 8); return i; }();
    std::vector<std::uint8_t> a, b;
    auto render_oblique = [&](const rn::MaterialAsset& m, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 2.5f, 2.5f}, rn::quat_from_euler_degrees(-45, 0, 0), {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "value" + std::to_string(n++), m, load, issues));
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
    };
    render_oblique(plain, a);
    rn::MaterialAsset level = plain;
    level.surface.parallax = 0.08f;
    level.textures["_ParallaxMap"] = "lv-half";
    render_oblique(level, b);
    std::size_t moved = 0;
    for (std::size_t i = 0; i < a.size(); ++i) if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 2) ++moved;
    if (moved >= 24) std::printf("    level parallax moved %zu\n", moved);
    JAGE_CHECK(moved < 24);  // 128 / 255 is not exactly 0.5: an offset of 0.0002 uv
    rn::MaterialAsset raised = plain;
    raised.surface.parallax = 0.08f;
    raised.textures["_ParallaxMap"] = "white";
    render_oblique(raised, b);
    moved = 0;
    for (std::size_t i = 0; i < a.size(); ++i) if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > 2) ++moved;
    if (moved <= 100) std::printf("    raised parallax moved %zu\n", moved);
    JAGE_CHECK(moved > 100);
    // the height that lies on the mesh and the tile's length: in the two columns of the middle the view goes along v alone, and the map stands so that
    // they lie inside a square
    const auto placed = [&](float depth, float surface, float ratio) {
        rn::MaterialAsset m = raised;
        m.surface.base_map_st.z = 0.0625f;
        m.surface.parallax = depth;
        m.surface.parallax_surface = surface;
        m.surface.parallax_ratio = ratio;
        std::vector<std::uint8_t> picture;
        render_oblique(m, picture);
        return picture;
    };
    const auto apart = [](const std::vector<std::uint8_t>& p, const std::vector<std::uint8_t>& q) {
        std::size_t texels = 0;
        for (std::uint32_t y = 0; y < 64; ++y) for (const std::uint32_t x : {31u, 32u}) if (std::abs(pixel(p, 64, x, y)[0] - pixel(q, 64, x, y)[0]) > 2) ++texels;
        return texels;
    };
    const std::vector<std::uint8_t> still = placed(0, 0.5f, 1), usual = placed(0.08f, 0.5f, 1), deeper = placed(0.08f, 0, 1), longer = placed(0.08f, 0.5f, 2);
    const std::size_t flush = apart(still, placed(0.08f, 1, 1)), unlong = apart(still, placed(0.08f, 0.5f, 0)), once = apart(still, usual), twice = apart(still, deeper), same = apart(deeper, longer);
    std::printf("    parallax in the middle: on the mesh %zu, no length %zu, as usual %zu, twice the depth %zu, the same by length %zu\n", flush, unlong, once, twice, same);
    JAGE_CHECK(flush == 0 && unlong == 0);
    JAGE_CHECK(once > 8 && twice > once && same == 0);  // from the lowest height and along a tile twice as long the shift is the same
    // the height in the mask's blue moves the surface as a map of its own does; without the switch the blue is not read
    jage::assets::Image ramp, mask;
    ramp.width = ramp.height = mask.width = mask.height = 32;
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
        const auto h = static_cast<std::uint8_t>(x * 4 + y * 3);
        ramp.pixels.insert(ramp.pixels.end(), {h, h, h, 255});
        mask.pixels.insert(mask.pixels.end(), {40, 255, h, 180});
    }
    images["lv-ramp"] = ramp;
    images["lv-height-mask"] = mask;
    rn::MaterialAsset masked = plain;
    masked.surface.parallax = 0.08f;
    masked.textures["_MetallicGlossMap"] = "lv-height-mask";
    std::vector<std::uint8_t> flat, own, blue;
    render_oblique(masked, flat);
    rn::MaterialAsset with_map = masked;
    with_map.textures["_ParallaxMap"] = "lv-ramp";
    render_oblique(with_map, own);
    masked.surface.height_from_mask = true;
    render_oblique(masked, blue);
    JAGE_CHECK(!own.empty() && own == blue && flat != own);
    // Simple Lit with the smoothness in the base alpha keeps albedo alpha times _BaseColor's alpha: clipped at 0.2
    rn::MaterialAsset simple;
    simple.shader = "SimpleLit";
    simple.surface.alpha_clip = true;
    simple.surface.cutoff = 0.5f;
    simple.surface.smoothness_channel = rn::SmoothnessChannel::AlbedoAlpha;
    simple.textures["_BaseMap"] = "lv-clear";
    JAGE_CHECK(near(simple.record().base_color[3], rn::kDefaultSmoothness));  // an opaque material's smoothness sits in the base colour's alpha here
    simple.surface.smoothness = 1;  // _BaseColor.a 1: the clip comes from the map's alpha alone
    render(simple, img);
    const float clear[3] = {0.25f, 0.25f, 0.25f};
    JAGE_CHECK(close_to(centre(img), clear, 1, "simple lit clipped"));
    // Lit with the smoothness in the base alpha clips on _BaseColor's alpha alone: drawn
    rn::MaterialAsset lit_clip = simple;
    lit_clip.shader = "Lit";
    lit_clip.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
    render(lit_clip, img);
    JAGE_CHECK(std::abs(static_cast<int>(centre(img)[0]) - static_cast<int>(linear_to_srgb8(0.25f))) > 4);
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, clear_coat_and_particle_specular_match_the_lit_lobe) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["white"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); return i; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t plane = renderer.meshes().add_primitive("coat-plane", rn::make_plane(6, 1));
    int n = 0;
    // a point light 2 above the centre: L = V = N; windowed inverse square with range 10
    const float intensity = 3, dist2 = 4, factor = dist2 / 100, window = (1 - factor * factor) * (1 - factor * factor), radiance = intensity * window / dist2;
    auto render = [&](const rn::MaterialAsset& m, std::vector<std::uint8_t>& out) {
        TopDown td({0, 0, 0, 1});
        (void)td.qs.add(renderer, {0, 0, 0}, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "brdf" + std::to_string(n++), m, load, issues));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = td.qs.world.create(types);
        td.qs.world.get<jage::scene::Transform>(e)->position = {0, 2, 0};
        rn::Light* l = td.qs.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, intensity); l->range = 10; l->shadows = false;
        td.qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(td.qs.world, center_settings(), out, error));
    };
    const float albedo[3] = {0.6f, 0.05f, 0.05f};
    const float smooth = 0.3f, coat_smooth = 0.5f;
    // Lit takes diffuse and reflected light together
    const float pr = 1 - smooth, r = std::max(pr * pr, 0.0078125f), r2 = std::max(r * r, 6.103515625e-5f);
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {albedo[0], albedo[1], albedo[2], 1};
    lit.surface.smoothness = smooth;
    std::vector<std::uint8_t> img;
    render(lit, img);
    {
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = (albedo[c] * 0.96f + 0.04f * direct_specular(r, r2)) * radiance;
        JAGE_CHECK(close_to(centre(img), expect, 2, "lit"));
    }
    // The coat widens the base lobe and changes its F0
    rn::MaterialAsset coat = lit;
    coat.shader = "ComplexLit";
    coat.surface.clear_coat = true;
    coat.surface.clear_coat_mask = 1;
    coat.surface.clear_coat_smoothness = coat_smooth;
    render(coat, img);
    {
        const float ieta = 1.0f / 1.5f, scale = ieta * ieta;
        const float base_rough = pr * pr, sigma = 2.0f / (base_rough * base_rough) - 2.0f;
        const float widened = std::sqrt(2.0f / (sigma * scale + 2.0f)), wpr = std::sqrt(widened);
        const float wr = std::max(wpr * wpr, 0.0078125f), wr2 = std::max(wr * wr, 6.103515625e-5f);
        const float root = std::sqrt(0.04f), under = (5 * root - 1) / (5 - root), f0 = under * under;  // manual 15, "Clear coat F0": 0 for F0 0.04
        const float cpr = 1 - coat_smooth, cr = std::max(cpr * cpr, 0.0078125f), cr2 = std::max(cr * cr, 6.103515625e-5f);
        const float coat_spec = 0.04f * direct_specular(cr, cr2), coat_fresnel = 0.04f;
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = ((albedo[c] * 0.96f + f0 * direct_specular(wr, wr2)) * (1 - coat_fresnel) + coat_spec) * radiance;
        JAGE_CHECK(close_to(centre(img), expect, 2, "clear coat"));
    }
    // F0 0 under the coat (manual 15, "Clear coat F0"): the Fresnel conversion reflects 0.04, a clamped fit would stay dark
    rn::MaterialAsset coat_air = coat;
    coat_air.surface.workflow = rn::WorkflowMode::Specular;
    coat_air.surface.spec_color = {0, 0, 0, 1};
    render(coat_air, img);
    {
        const float ieta = 1.0f / 1.5f, scale = ieta * ieta;
        const float base_rough = pr * pr, sigma = 2.0f / (base_rough * base_rough) - 2.0f;
        const float widened = std::sqrt(2.0f / (sigma * scale + 2.0f)), wpr = std::sqrt(widened);
        const float wr = std::max(wpr * wpr, 0.0078125f), wr2 = std::max(wr * wr, 6.103515625e-5f);
        const float root = 0.0f, under = (5 * root - 1) / (5 - root), f0 = under * under;
        const float cpr = 1 - coat_smooth, cr = std::max(cpr * cpr, 0.0078125f), cr2 = std::max(cr * cr, 6.103515625e-5f);
        const float coat_spec = 0.04f * direct_specular(cr, cr2), coat_fresnel = 0.04f;
        float expect[3], expect_dark[3];
        for (int c = 0; c < 3; ++c) {
            expect[c] = ((albedo[c] + f0 * direct_specular(wr, wr2)) * (1 - coat_fresnel) + coat_spec) * radiance;
            expect_dark[c] = (albedo[c] * (1 - coat_fresnel) + coat_spec) * radiance;
        }
        JAGE_CHECK(near(f0, 0.04f));
        JAGE_CHECK(close_to(centre(img), expect, 2, "clear coat over F0 0"));
        JAGE_CHECK(!close_to(centre(img), expect_dark, 2, "clear coat over F0 0 with a clamped fit (must differ)"));
    }
    // Particles Simple Lit: _SPECGLOSSMAP takes the map alone; Blinn-Phong N.H = 1 with camera and light on the axis
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 4, 4, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("spec-quad", q.vertices, q.indices);
    auto render_quad = [&](const rn::MaterialAsset& m, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = qs.world.get<rn::Environment>(qs.world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->reflection_intensity = 0;
        (void)qs.add(renderer, {0, 0, 0}, quad, rn::add_material_asset(renderer.materials(), renderer.textures(), "brdf" + std::to_string(n++), m, load, issues));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(e)->position = {0, 0, 2};
        rn::Light* l = qs.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, intensity); l->range = 10; l->shadows = false;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world, center_settings(), out, error));
    };
    rn::MaterialAsset part;
    part.shader = "ParticlesSimpleLit";
    part.particle.base_color = {0.2f, 0.2f, 0.2f, 1};
    part.particle.specular_highlights = true;
    part.particle.spec_color = {0, 0, 0, 1};
    part.particle.smoothness = 0.5f;
    part.textures["_SpecGlossMap"] = "white";
    render_quad(part, img);
    {
        // diffuse albedo * radiance + specular 1 * radiance (the map's alpha 1 is the smoothness: pow(1, n) = 1)
        const float v = 0.2f * radiance + 1.0f * radiance;
        const float expect[3] = {v, v, v};
        JAGE_CHECK(close_to(centre(img), expect, 2, "particle spec map"));
    }
    JAGE_CHECK(issues.empty());
}

// The particle shaders take the uv as it comes (manual 15, "Particles"): a tiling in the record moves the texels of Unlit and Simple Lit alone.
JAGE_TEST(urpshadersgpu, particle_shaders_draw_the_same_pixels_whatever_the_base_maps_tiling) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["tiling-checker"] = [] { jage::assets::Image i; i.width = i.height = 32; i.pixels = rn::make_checker(32, 4); for (std::size_t a = 3; a < i.pixels.size(); a += 4) i.pixels[a] = 255; return i; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("tiling-quad", q.vertices, q.indices);
    // the quad before the camera under a point light on the axis, no ambient light
    auto render = [&](std::uint32_t material, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = qs.world.get<rn::Environment>(qs.world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->reflection_intensity = 0;
        (void)qs.add(renderer, {0, 0, 0}, mesh, material);
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(e)->position = {0, 0, 2};
        rn::Light* l = qs.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 3.0f); l->range = 10; l->shadows = false;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), out, error));
    };
    // pixels with a channel further apart than the tolerance
    auto differing = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int tolerance) {
        std::size_t count = a.size() == b.size() ? 0 : a.size() / 4 + b.size() / 4;
        for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
            bool apart = false;
            for (std::size_t c = 0; c < 4; ++c) if (std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])) > tolerance) apart = true;
            if (apart) ++count;
        }
        return count;
    };
    struct Case { const char* shader; bool particles; };
    for (const Case& c : {Case{"ParticlesUnlit", true}, Case{"ParticlesLit", true}, Case{"Unlit", false}, Case{"SimpleLit", false}}) {
        rn::MaterialAsset m;
        m.shader = c.shader;
        m.textures["_BaseMap"] = "tiling-checker";
        const std::string key = std::string("tiling-") + c.shader;
        const std::uint32_t untiled = rn::add_material_asset(renderer.materials(), renderer.textures(), key, m, load, issues);
        const rn::GpuMaterial* base = renderer.materials().record(untiled);
        JAGE_CHECK(base != nullptr);
        if (base == nullptr) continue;
        // the same record with _BaseMap_ST 1.2 x 1.8 and an offset of 0.2, 0.1, added as a property block's copy is
        rn::GpuMaterial record = *base;
        record.tiling_offset[0] = 1.2f; record.tiling_offset[1] = 1.8f; record.tiling_offset[2] = 0.2f; record.tiling_offset[3] = 0.1f;
        const std::uint32_t tiled = renderer.materials().add(key + "-tiled", record, c.shader, false, false, renderer.materials().window(untiled));
        std::vector<std::uint8_t> first, second;
        render(untiled, first);
        render(tiled, second);
        // the checker shows on the quad: the frame is no flat colour that would compare equal anyway
        const int spread = red_spread(first, 64, 20, 44);
        if (spread <= 40) std::printf("    %s: the checker's red spreads over %d levels\n", c.shader, spread);
        JAGE_CHECK(spread > 40);
        const std::size_t moved = differing(first, second, c.particles ? 0 : 2);
        if (c.particles ? moved != 0 : moved <= 100) std::printf("    %s: %zu pixels differ with the tiling\n", c.shader, moved);
        JAGE_CHECK(c.particles ? moved == 0 : moved > 100);
    }
    JAGE_CHECK(issues.empty());
}

// Simple Lit's _SpecularHighlights is its specular source (manual 15): on, a light adds Blinn-Phong's highlight, off the diffuse term alone.
JAGE_TEST(urpshadersgpu, simple_lit_without_specular_highlights_draws_the_diffuse_term_alone) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    const std::uint32_t plane = renderer.meshes().add_primitive("highlight-plane", rn::make_plane(6, 1));
    int n = 0;
    // a point light 2 above the centre: L = V = N, N.H = 1; the windowed inverse square falloff with range 10
    const float intensity = 3, dist2 = 4, factor = dist2 / 100, window = (1 - factor * factor) * (1 - factor * factor), radiance = intensity * window / dist2;
    auto render = [&](const rn::MaterialAsset& m, std::vector<std::uint8_t>& out, sc::Vec3 light = {0, 2, 0}) {
        TopDown td({0, 0, 0, 1});
        (void)td.qs.add(renderer, {0, 0, 0}, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "highlight" + std::to_string(n++), m, none, issues));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = td.qs.world.create(types);
        td.qs.world.get<jage::scene::Transform>(e)->position = light;
        rn::Light* l = td.qs.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, intensity); l->range = 10; l->shadows = false;
        td.qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(td.qs.world, center_settings(), out, error));
    };
    const float albedo = 0.2f, spec[3] = {0.3f, 0.2f, 0.1f};
    rn::MaterialAsset lit;
    lit.shader = "SimpleLit";
    lit.surface.base_color = {albedo, albedo, albedo, 1};
    lit.surface.spec_color = {spec[0], spec[1], spec[2], 1};
    lit.surface.smoothness = 0.5f;
    lit.surface.specular_highlights = true;
    JAGE_CHECK((lit.record().flags & rn::kSpecularHighlightsOff) == 0);
    std::vector<std::uint8_t> img;
    render(lit, img);
    {
        // diffuse albedo * radiance + specular colour * radiance (pow(N.H, shininess) = 1 on the axis)
        const float expect[3] = {(albedo + spec[0]) * radiance, (albedo + spec[1]) * radiance, (albedo + spec[2]) * radiance};
        JAGE_CHECK(close_to(centre(img), expect, 2, "simple lit with highlights"));
    }
    // A light 30 degrees off the axis puts the halfway vector 15 degrees from the normal.
    render(lit, img, {1, std::sqrt(3.0f), 0});
    {
        const float nl = std::sqrt(3.0f) / 2, nh = std::sqrt((1 + nl) / 2);
        const float alpha = (1 - lit.surface.smoothness) * (1 - lit.surface.smoothness);
        const float lobe = std::pow(nh, 2 / (alpha * alpha) - 2);
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = (albedo + spec[c] * lobe) * nl * radiance;
        JAGE_CHECK(close_to(centre(img), expect, 2, "off-axis Simple Lit"));
    }
    // A matte highlight fades with the light's angle: at 80 degrees it is as weak as the diffuse term.
    rn::MaterialAsset rough = lit;
    rough.surface.smoothness = 0;
    render(rough, img, {2 * std::sin(1.3962634f), 2 * std::cos(1.3962634f), 0});
    {
        const float nl = std::cos(1.3962634f);
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = (albedo + spec[c]) * nl * radiance;
        JAGE_CHECK(close_to(centre(img), expect, 2, "matte Simple Lit beside the shadow line"));
    }
    rn::MaterialAsset matte = lit;
    matte.surface.specular_highlights = false;
    JAGE_CHECK((matte.record().flags & rn::kSpecularHighlightsOff) != 0);
    render(matte, img);
    {
        const float expect[3] = {albedo * radiance, albedo * radiance, albedo * radiance};
        JAGE_CHECK(close_to(centre(img), expect, 2, "simple lit without highlights"));
    }
    JAGE_CHECK(issues.empty());
}

// A lit graph's tangent-space normal shades in world space through the mesh's frame, bitangent cross(N, T) times the tangent's sign: debug view 2.
JAGE_TEST(urpshadersgpu, a_lit_graphs_tangent_space_normal_shades_as_the_world_normal_of_the_turned_mesh) {
    namespace sg = jage::shadergraph;
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    // a lit graph whose normal block holds the constant (0.36, 0.48, 0.8): no map, the frame alone decides the world normal
    sg::Graph graph = sg::new_graph("world-normal", sg::TargetMaterial::Lit);
    const auto block_of = [&](std::string_view descriptor) {
        for (const std::string& b : graph.fragment_blocks) if (const auto* node = graph.find_node(b); node != nullptr && node->setting("descriptor") == descriptor) return b;
        std::string id;
        JAGE_CHECK(sg::add_block(graph, descriptor, id, error));
        return id;
    };
    const float ts[3] = {0.36f, 0.48f, 0.8f};
    std::string tilt;  // a node of its own: the block's input is bound to the mesh's normal and reads no value written on it
    JAGE_CHECK(sg::add_node(graph, "Vector3", 0, 0, json::Value(json::Object{}), tilt, error));
    for (int i = 0; i < 3; ++i) JAGE_CHECK(sg::set_input(graph, tilt, i + 1, sg::float_value(ts[i]), error));
    JAGE_CHECK(sg::connect(graph, tilt, 0, block_of("SurfaceDescription.NormalTS"), 0, error));
    if (!error.empty()) std::printf("    graph: %s\n", error.c_str());
    const std::string key = "world-normal-graph";
    const json::Value material = sg::default_material(graph, key, key);
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    const std::uint32_t mat = rn::add_graph_material(renderer.materials(), renderer.textures(), key, graph, key, material, none, sg::GenerateOptions{}, issues);
    for (const std::string& issue : issues) std::printf("    %s\n", issue.c_str());
    JAGE_CHECK(issues.empty());
    // the quad's frame: tangent +x, normal +z, bitangent +y; its twin with the tangent's sign negated: bitangent -y
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("world-normal-quad", q.vertices, q.indices);
    for (rn::GpuVertex& v : q.vertices) v.tw = -1;
    const std::uint32_t mirrored = renderer.meshes().add_vertices("world-normal-quad-mirrored", q.vertices, q.indices);
    // turned 30 degrees about y: the tangent (cos, 0, -sin), the normal (sin, 0, cos)
    const float half = 15.0f * 3.14159265f / 180.0f, c30 = std::cos(2 * half), s30 = std::sin(2 * half);
    const sc::Quat turned{0, std::sin(half), 0, std::cos(half)};
    auto normals = [&](std::uint32_t mesh, const sc::Quat& rot, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat, rot);
        rn::RenderSettings s = small_settings();
        s.debug_view = 2;
        bool ok = true;
        for (std::uint32_t f = 0; f <= renderer.still_frames(); ++f) ok = renderer.render_to_image(qs.world, s, out, error) && ok;
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
    };
    // debug view 2 writes the world normal times 0.5 plus 0.5
    auto shown = [](float x, float y, float z, float* out) { out[0] = x * 0.5f + 0.5f; out[1] = y * 0.5f + 0.5f; out[2] = z * 0.5f + 0.5f; };
    std::vector<std::uint8_t> img;
    float expect[3];
    normals(quad, sc::Quat{}, img);
    shown(ts[0], ts[1], ts[2], expect);
    JAGE_CHECK(close_to(pixel(img, 64, 32, 32), expect, 2, "unturned"));
    normals(quad, turned, img);
    shown(ts[0] * c30 + ts[2] * s30, ts[1], ts[2] * c30 - ts[0] * s30, expect);
    JAGE_CHECK(close_to(pixel(img, 64, 32, 32), expect, 2, "turned"));
    normals(mirrored, turned, img);
    shown(ts[0] * c30 + ts[2] * s30, -ts[1], ts[2] * c30 - ts[0] * s30, expect);
    JAGE_CHECK(close_to(pixel(img, 64, 32, 32), expect, 2, "turned, the tangent's sign negated"));
}

JAGE_TEST(urpshadersgpu, terrain_weights_groups_base_map_height_blend_and_normal_scale) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "Terrain Lit")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    const float colors[5][3] = {{0.6f, 0.1f, 0.1f}, {0.1f, 0.6f, 0.1f}, {0.1f, 0.1f, 0.6f}, {0.5f, 0.5f, 0.1f}, {0.1f, 0.5f, 0.5f}};
    for (int i = 0; i < 5; ++i) images["l" + std::to_string(i)] = solid_image(8, colors[i][0], colors[i][1], colors[i][2], 1);
    auto control = [](std::uint8_t r, std::uint8_t g) { jage::assets::Image c; c.width = c.height = 8; c.pixels.assign(8 * 8 * 4, 0); for (std::size_t p = 0; p < c.pixels.size(); p += 4) { c.pixels[p] = r; c.pixels[p + 1] = g; } return c; };
    images["c_quarter"] = control(64, 191);   // weights 0.25 and 0.75 (64 / 255, 191 / 255)
    images["c_half"] = control(128, 0);
    images["c_halfhalf"] = control(128, 128);
    images["c1_half"] = control(128, 0);       // group 1: layer 4 at 0.5
    images["c1_none"] = control(0, 0);
    images["c_full"] = control(255, 0);
    images["mask_high"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) { i.pixels[p + 1] = 255; i.pixels[p + 2] = 255; } return i; }();  // height 1
    images["mask_low"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) i.pixels[p + 1] = 255; return i; }();                            // height 0
    images["nrm"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) { i.pixels[p] = 166; i.pixels[p + 1] = 128; i.pixels[p + 2] = 249; i.pixels[p + 3] = 255; } return i; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t ground = renderer.meshes().add_primitive("terrain-values", rn::make_terrain_mesh(6, 6, 8, 0));
    const std::uint32_t plane = renderer.meshes().add_primitive("terrain-ref-plane", rn::make_plane(6, 1));
    int n = 0;
    auto render = [&](const rn::MaterialAsset& m, std::uint32_t mesh, std::vector<std::uint8_t>& out, std::uint32_t debug = 0) {
        TopDown td({1, 1, 1, 1});
        (void)td.qs.add(renderer, {0, 0, 0}, mesh, rn::add_material_asset(renderer.materials(), renderer.textures(), "tv" + std::to_string(n++), m, load, issues));
        rn::RenderSettings s = center_settings();
        s.debug_view = debug;
        JAGE_CHECK(renderer.render_to_image(td.qs.world, s, out, error));
    };
    rn::MaterialAsset ref;
    ref.shader = "Lit";
    ref.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
    ref.surface.smoothness = 0;
    std::vector<std::uint8_t> img;
    render(ref, plane, img);
    const float k = srgb_to_linear(centre(img)[0]) / (0.5f * 0.96f);
    auto terrain = [&](int layers, const char* c0, const char* c1) {
        rn::MaterialAsset t;
        t.shader = "TerrainLit";
        t.terrain.terrain_size = {6, 6};
        t.terrain.basemap_resolution = 32;
        for (int i = 0; i < layers; ++i) { rn::TerrainLayerProperties l; l.tile_size = {1, 1}; l.smoothness = 0; t.terrain.layers.push_back(l); t.textures["_Splat" + std::to_string(i)] = "l" + std::to_string(i); }
        t.textures["_Control"] = c0;
        if (c1 != nullptr) t.textures["_Control1"] = c1;
        return t;
    };
    // the blend of two layers by their control weights: albedo = sum of weight * layer
    render(terrain(2, "c_quarter", nullptr), ground, img);
    {
        const float w0 = 64.0f / 255, w1 = 191.0f / 255;
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * (w0 * quantised(colors[0][c]) + w1 * quantised(colors[1][c])) / (w0 + w1) * (w0 + w1);
        JAGE_CHECK(close_to(centre(img), expect, 2, "two layers"));
    }
    // two groups: each lit on its own and weighted by its sum (the add pass), 0.5 and 0.5
    render(terrain(5, "c_half", "c1_half"), ground, img);
    {
        const float w = 128.0f / 255;
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * (w * quantised(colors[0][c]) + w * quantised(colors[4][c]));
        JAGE_CHECK(close_to(centre(img), expect, 2, "two groups"));
    }
    {
        images["c1_step"] = control(1, 0);
        render(terrain(5, "c1_none", "c1_step"), ground, img);
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * quantised(colors[4][c]) / 255;
        JAGE_CHECK(close_to(centre(img), expect, 2, "one control step in the second group"));
    }
    // The base map (distance 0) reads the surface the forward pass shows.
    auto mask = [](std::uint8_t r, std::uint8_t b) { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 0); for (std::size_t p = 0; p < 64; p += 4) { i.pixels[p] = r; i.pixels[p + 1] = 255; i.pixels[p + 2] = b; } return i; };
    images["mask_metal"] = mask(255, 0);    // metallic 1 through a full remap
    images["mask_up"] = mask(0, 255);       // raw height 1
    images["mask_level"] = mask(0, 40);
    images["mask_down"] = mask(0, 0);       // raw height 0
    images["c_layer2"] = [] { jage::assets::Image c; c.width = c.height = 8; c.pixels.assign(8 * 8 * 4, 0); for (std::size_t p = 0; p < c.pixels.size(); p += 4) c.pixels[p + 2] = 255; return c; }();
    auto near_and_far = [&](rn::MaterialAsset m, const char* what) {
        std::vector<std::uint8_t> near_img, far_img;
        render(m, ground, near_img);
        m.terrain.basemap_distance = 0;
        render(m, ground, far_img);
        const float expect[3] = {srgb_to_linear(centre(near_img)[0]), srgb_to_linear(centre(near_img)[1]), srgb_to_linear(centre(near_img)[2])};
        JAGE_CHECK(close_to(centre(far_img), expect, 3, what));
        return std::vector<std::uint8_t>(centre(near_img), centre(near_img) + 3);
    };
    {
        // Layer 2 keeps its own metallic remap even when layer 3 scales by 0.2.
        rn::MaterialAsset m = terrain(4, "c_layer2", nullptr);
        for (int i = 2; i < 4; ++i) m.textures["_Mask" + std::to_string(i)] = "mask_metal";
        m.terrain.layers[3].mask_map_remap_max = {0.2f, 1, 1, 1};
        const std::vector<std::uint8_t> px = near_and_far(m, "base map metallic remap");
        // metallic 1: no diffuse under the flat ambient; the low profile (the GL classes) reads no mask map
        JAGE_CHECK(renderer.low_profile() || px[0] + px[1] + px[2] < 12);
    }
    {
        // With five layers the bake and the near pass both use the control weights.
        rn::MaterialAsset m = terrain(5, "c_halfhalf", "c1_none");
        m.terrain.enable_height_blend = true;
        m.textures["_Mask0"] = "mask_up";
        m.textures["_Mask1"] = "mask_down";
        (void)near_and_far(m, "base map height blend over four layers");
    }
    {
        // The remap turns layer 1 up and layer 0 down.
        rn::MaterialAsset m = terrain(2, "c_halfhalf", nullptr);
        m.terrain.enable_height_blend = true;
        m.textures["_Mask0"] = "mask_up";
        m.textures["_Mask1"] = "mask_down";
        m.terrain.layers[0].mask_map_remap_max = {1, 1, 0, 1};
        m.terrain.layers[1].mask_map_remap_min = {0, 0, 1, 0};
        const std::vector<std::uint8_t> px = near_and_far(m, "base map remapped heights");
        JAGE_CHECK(px[1] > px[0] + 20);  // layer 1 (green) on top
    }
    {
        rn::MaterialAsset m = terrain(2, "c_quarter", nullptr);
        m.terrain.enable_height_blend = true;
        m.terrain.height_transition = 0.375f;
        m.terrain.layers[0].mask_map_remap_min.z = m.terrain.layers[0].mask_map_remap_max.z = 0.625f;
        m.terrain.layers[1].mask_map_remap_max.z = 0;
        const auto shares = [&](const char* what, float a, float b) {
            const auto px = near_and_far(m, what);
            float expect[3];
            for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * (a * quantised(colors[0][c]) + b * quantised(colors[1][c])) / (a + b);
            JAGE_CHECK(close_to(px.data(), expect, 3, what));
        };
        constexpr float red = 64.0f / 255, green = 191.0f / 255;
        shares("two levels: the lower one shows where its paint exceeds the step", red, green - 0.625f);
        // Layers of one height keep their paint, without a map and with maps whose heights are level
        m.terrain.height_transition = 0.1f;
        m.terrain.layers[0].mask_map_remap_min.z = 0; m.terrain.layers[0].mask_map_remap_max.z = m.terrain.layers[1].mask_map_remap_max.z = 1;
        shares("no height map: the paint", red, green);
        m.textures["_Mask0"] = m.textures["_Mask1"] = "mask_level";
        shares("level height maps: the paint", red, green);
        // Heights 1 and 0 under the pixel, the opposite in a patch it does not read: the band keeps the lower layer out
        const auto patched = [](std::uint8_t height, std::uint8_t patch) {
            jage::assets::Image i;
            i.width = i.height = 16;
            i.pixels.assign(1024, 0);
            for (std::size_t t = 0; t < 256; ++t) { i.pixels[t * 4 + 1] = 255; i.pixels[t * 4 + 2] = t % 16 >= 6 && t % 16 < 10 && t / 16 >= 6 && t / 16 < 10 ? patch : height; }
            return i;
        };
        images["mask_stones"] = patched(255, 0);
        images["mask_gaps"] = patched(0, 255);
        m.textures["_Mask0"] = "mask_stones"; m.textures["_Mask1"] = "mask_gaps";
        if (renderer.low_profile()) shares("height maps: the paint", red, green);
        else shares("height maps: the band", 1, 0);
    }
    {
        // Even two zero opacities give the ground a well-defined colour.
        rn::MaterialAsset m = terrain(2, "c_quarter", nullptr);
        for (int i = 0; i < 2; ++i) {
            const std::string name = "thin" + std::to_string(i);
            images[name] = solid_image(8, colors[i][0], colors[i][1], colors[i][2], 0);
            m.textures["_Splat" + std::to_string(i)] = name;
            m.terrain.layers[static_cast<std::size_t>(i)].diffuse_remap_min.w = 1;
        }
        const auto px = near_and_far(m, "base map at zero density");
        constexpr float a = 64 * 64, b = 191 * 191;
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * (a * quantised(colors[0][c]) + b * quantised(colors[1][c])) / (a + b);
        JAGE_CHECK(close_to(px.data(), expect, 3, "density at zero opacity"));
    }
    {
        // Equal densities keep the two shares equal.
        rn::MaterialAsset m = terrain(2, "c_halfhalf", nullptr);
        for (rn::TerrainLayerProperties& l : m.terrain.layers) l.diffuse_remap_min = {0, 0, 0, 1};
        const std::vector<std::uint8_t> px = near_and_far(m, "base map opacity as density");
        const float w = 128.0f / 255;
        float expect[3];
        for (int c = 0; c < 3; ++c) expect[c] = k * 0.96f * 2 * w * 0.5f * (quantised(colors[0][c]) + quantised(colors[1][c]));
        JAGE_CHECK(close_to(px.data(), expect, 3, "opacity as density"));
    }
    // Debug view 2 shows the world normal after scaling xy by _NormalScale and rebuilding z.
    rn::MaterialAsset nm = terrain(1, "c_full", nullptr);
    nm.terrain.layers[0].normal_scale = 2;
    nm.textures["_Normal0"] = "nrm";
    render(nm, ground, img, 2);
    {
        const float x = (166.0f / 255 * 2 - 1) * 2, y = (128.0f / 255 * 2 - 1) * 2, z = std::sqrt(1 - std::min(1.0f, x * x + y * y));
        const float l = std::sqrt(x * x + y * y + z * z);
        // The rows (-T, B, N) with T = cross((0, 0, 1), up) = -x, B = cross(N, T) = +z: world (x, z, y)
        const float wn[3] = {x / l, z / l, y / l};
        const float expect[3] = {wn[0] * 0.5f + 0.5f, wn[1] * 0.5f + 0.5f, wn[2] * 0.5f + 0.5f};
        JAGE_CHECK(close_to(centre(img), expect, 2, "normal scale"));
    }
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, a_sun_shadow_eases_out_over_distance_and_at_least_one_texel) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "sun shadow fade")) return;
    rn::Renderer& renderer = sh.renderer();
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {1, 1, 1, 1};
    lit.surface.specular_highlights = false;
    std::vector<std::string> issues;
    const auto material = rn::add_material_asset(renderer.materials(), renderer.textures(), "fade-white", lit, {}, issues);
    JAGE_CHECK(issues.empty());
    TopDown td({0, 0, 0, 1});
    auto& w = td.qs.world;
    (void)td.qs.add(renderer, {}, renderer.meshes().add_primitive("fade-floor", rn::make_plane(6, 1)), material);
    const auto box = td.qs.add(renderer, {0, 1, 0}, renderer.meshes().add_primitive("fade-box", rn::make_cube(1)), material);
    w.get<rn::MeshRenderer>(box)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    const auto sun = w.create<jage::scene::Transform, rn::Light>();
    w.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::Light& light = *w.get<rn::Light>(sun);
    light.kind = rn::LightKind::Directional;
    rn::set_reference_intensity(light, 1);
    auto settings = center_settings();
    settings.shadows = true;
    settings.shadow_levels = 1;
    settings.shadow_atlas = 1024;
    settings.shadow_distance = 4;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    const auto check = [&](float distance, float share, float t) {
        w.get<jage::scene::Transform>(td.qs.camera)->position.y = distance;
        w.advance_tick();
        settings.shadow_fade = share;
        std::string error;
        std::vector<std::uint8_t> pixels;
        if (!renderer.render_to_image(w, settings, pixels, error)) { JAGE_CHECK(false); return; }
        const float v = 0.96f * t * t * (3 - 2 * t);
        const float expected[] = {v, v, v};
        JAGE_CHECK(close_to(centre(pixels), expected, 2, "sun fade"));
    };
    check(2.5f, 0.5f, 0.25f);
    if (renderer.shadow_views().empty()) { JAGE_CHECK(false); return; }
    const float texel = renderer.shadow_views().front().texel_world;
    w.get<rn::Light>(sun)->source_angle = 1;
    check(4 - 0.5f * texel, 0, 0.5f);
}

JAGE_TEST(urpshadersgpu, shadows_clip_on_base_colour_alpha_with_smoothness_in_the_base_alpha) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["clear"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); for (std::size_t p = 3; p < 64; p += 4) i.pixels[p] = 0; return i; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t cube = renderer.meshes().add_primitive("shadow-cube", rn::make_cube(1));
    int n = 0;
    auto written = [&](const rn::MaterialAsset& m) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, cube, rn::add_material_asset(renderer.materials(), renderer.textures(), "sc" + std::to_string(n++), m, load, issues));
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = qs.world.create(types);
        qs.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
        rn::Light* l = qs.world.get<rn::Light>(e);
        l->kind = rn::LightKind::Directional; l->shadows = true; rn::set_reference_intensity(*l, 1);
        qs.world.advance_tick();
        rn::RenderSettings s = small_settings();
        s.shadows = true;
        s.shadow_atlas = 1024;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, s, img, error));
        std::vector<float> atlas;
        std::uint32_t size = 0;
        JAGE_CHECK(renderer.read_shadow_atlas(atlas, size));
        // the frame's level tiles: a cached atlas keeps what earlier worlds left outside them
        std::size_t count = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0) continue;
            for (std::uint32_t y = v.y; y < v.y + v.size && y < size; ++y)
                for (std::uint32_t x = v.x; x < v.x + v.size && x < size; ++x) count += atlas[static_cast<std::size_t>(y) * size + x] < 1.0f ? 1u : 0u;
        }
        return count;
    };
    rn::MaterialAsset m;
    m.shader = "Lit";
    m.surface.alpha_clip = true;
    m.surface.cutoff = 0.5f;
    m.textures["_BaseMap"] = "clear";  // base alpha 0 everywhere
    JAGE_CHECK(written(m) == 0);     // clipped by the base map's alpha
    m.surface.smoothness_channel = rn::SmoothnessChannel::AlbedoAlpha;  // the base alpha is smoothness: _BaseColor.a (1) clips
    JAGE_CHECK(written(m) > 100);
    m.shader = "SimpleLit";          // Simple Lit clips on its forward pass's alpha, the base map's times _BaseColor's
    JAGE_CHECK(written(m) == 0);
    JAGE_CHECK(issues.empty());
}

// ---- transparent renderers cast shadows; only an alpha-clipped material clips its caster ----
namespace {
struct ShadowProbe {
    rn::Renderer& renderer;
    std::string error;
    std::vector<std::string> issues;
    std::map<std::string, jage::assets::Image> images;
    std::uint32_t plane = 0;
    int n = 0;
    explicit ShadowProbe(rn::Renderer& r) : renderer(r) {
        // left half transparent, right half opaque
        jage::assets::Image half; half.width = half.height = 8; half.pixels.assign(8 * 8 * 4, 255);
        for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 4; ++x) half.pixels[(y * 8 + x) * 4 + 3] = 0;
        images["half"] = half;
        images["clear"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); for (std::size_t p = 3; p < 64; p += 4) i.pixels[p] = 0; return i; }();
        plane = renderer.meshes().add_primitive("ts-plane", rn::make_plane(2, 1));
    }
    std::uint32_t material(const rn::MaterialAsset& m) {
        const rn::MaterialTextureLoader load = [this](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
        return rn::add_material_asset(renderer.materials(), renderer.textures(), "ts" + std::to_string(n++), m, load, issues);
    }
    float last_texel_world = 1;
    struct Result { std::size_t texels = 0; std::size_t expected = 0; bool camera_blank = false; bool camera_centre_drawn = false; };
    // a 2 x 2 plane at the origin (up, or down when flipped) under a downward light; every run builds a new world
    Result run(std::uint32_t mat, rn::ShadowCastingMode mode, bool flipped) {
        QuadScene qs;
        qs.make_camera({0, 3, 3}, rn::quat_from_euler_degrees(-45, 0, 0), {0, 0, 0, 1});
        const jage::ecs::Entity caster = qs.add(renderer, {0, 0, 0}, plane, mat);
        {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity l = qs.world.create(types);
            qs.world.get<jage::scene::Transform>(l)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            rn::Light* light = qs.world.get<rn::Light>(l);
            light->kind = rn::LightKind::Directional; light->shadows = true; rn::set_reference_intensity(*light, 1);
        }
        rn::MeshRenderer* mr = qs.world.get<rn::MeshRenderer>(caster);
        mr->shadow_casting_mode = mode;
        renderer.bind_material(mr->material.id, mat);
        qs.world.get<jage::scene::Transform>(caster)->rotation = flipped ? rn::quat_from_euler_degrees(180, 0, 0) : sc::Quat{};
        qs.world.advance_tick();
        rn::RenderSettings s = small_settings();
        s.shadows = true;
        s.shadow_atlas = 2048;
        s.shadow_levels = 1;
        s.shadow_distance = 6;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(qs.world, s, img, error));
        Result r;
        r.camera_blank = true;
        for (std::size_t i = 0; i < img.size(); i += 4) if (img[i] != 0 || img[i + 1] != 0 || img[i + 2] != 0) r.camera_blank = false;
        const std::uint8_t* c = pixel(img, 64, 32, 40);
        r.camera_centre_drawn = c[0] != 0 || c[1] != 0 || c[2] != 0;
        std::vector<float> atlas;
        std::uint32_t size = 0;
        JAGE_CHECK(renderer.read_shadow_atlas(atlas, size));
        const std::vector<rn::ShadowView>& views = renderer.shadow_views();
        if (views.empty()) return r;
        // the first cascade's tile: the plane's 2 x 2 world units over texel_world squared
        const rn::ShadowView& v = views[0];
        for (std::uint32_t y = v.y; y < v.y + v.size; ++y) for (std::uint32_t x = v.x; x < v.x + v.size; ++x) if (atlas[static_cast<std::size_t>(y) * size + x] < 1.0f) ++r.texels;
        r.expected = static_cast<std::size_t>(4.0f / (v.texel_world * v.texel_world));
        last_texel_world = v.texel_world;
        return r;
    }
};
bool within(std::size_t got, std::size_t want, double tolerance) { return std::fabs(static_cast<double>(got) - static_cast<double>(want)) <= static_cast<double>(want) * tolerance; }
}  // namespace

JAGE_TEST(urpshadersgpu, transparent_casters_fill_the_shadow_map) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    ShadowProbe probe(sh.renderer());
    {
        rn::MaterialAsset opaque;
        opaque.shader = "Lit";
        rn::MaterialAsset glass = opaque;
        glass.surface.surface = rn::SurfaceType::Transparent;
        glass.surface.base_color = {0.2f, 0.5f, 1.0f, 0.3f};
        const auto o = probe.run(probe.material(opaque), rn::ShadowCastingMode::On, false);
        const auto t = probe.run(probe.material(glass), rn::ShadowCastingMode::On, false);
        // the plane's 2 x 2 world units are `side` texels long; rasterisation covers floor(side) to ceil(side) texels per axis
        const double side = 2.0 / static_cast<double>(probe.last_texel_world);
        JAGE_CHECK(o.texels >= static_cast<std::size_t>(std::floor(side) * std::floor(side)) && o.texels <= static_cast<std::size_t>(std::ceil(side) * std::ceil(side)));
        JAGE_CHECK(t.texels == o.texels);  // without alpha clipping a transparent material casts a full opaque shadow (alpha 0.3 is no part of it)
        // a transparent material with alpha clipping clips the shadow on base map alpha times _BaseColor.a against the cutoff
        glass.surface.alpha_clip = true;
        glass.surface.cutoff = 0.5f;
        glass.surface.base_color = {0.2f, 0.5f, 1.0f, 1.0f};
        glass.textures["_BaseMap"] = "clear";
        JAGE_CHECK(probe.run(probe.material(glass), rn::ShadowCastingMode::On, false).texels == 0);
        glass.textures["_BaseMap"] = "half";
        const auto h = probe.run(probe.material(glass), rn::ShadowCastingMode::On, false);
        JAGE_CHECK(within(h.texels, o.texels / 2, 0.08));  // the opaque half of the map
        glass.textures.clear();
        glass.surface.base_color = {0.2f, 0.5f, 1.0f, 0.3f};  // _BaseColor.a 0.3 under the cutoff 0.5: nothing casts
        JAGE_CHECK(probe.run(probe.material(glass), rn::ShadowCastingMode::On, false).texels == 0);
        // Cast Shadows Off casts nothing
        JAGE_CHECK(probe.run(probe.material(opaque), rn::ShadowCastingMode::Off, false).texels == 0);
    }
    // Shadows Only draws no camera pixels but the shadow, and Two Sided renders back faces (the same rig)
    {
        rn::MaterialAsset glass;
        glass.shader = "Lit";
        glass.surface.surface = rn::SurfaceType::Transparent;
        glass.surface.base_color = {1.0f, 1.0f, 1.0f, 0.5f};
        const std::uint32_t mat = probe.material(glass);
        const auto on = probe.run(mat, rn::ShadowCastingMode::On, false);
        JAGE_CHECK(!on.camera_blank && on.camera_centre_drawn && on.texels > 1000);
        const auto only = probe.run(mat, rn::ShadowCastingMode::ShadowsOnly, false);
        JAGE_CHECK(only.camera_blank && !only.camera_centre_drawn);  // not a single camera pixel
        JAGE_CHECK(only.texels == on.texels);                          // the same shadow
        // a plane facing away from the light casts: every caster draws both faces
        JAGE_CHECK(probe.run(mat, rn::ShadowCastingMode::On, true).texels == on.texels);
        const auto two = probe.run(mat, rn::ShadowCastingMode::TwoSided, true);
        JAGE_CHECK(two.texels == on.texels);
        JAGE_CHECK(probe.run(mat, rn::ShadowCastingMode::TwoSided, false).texels == on.texels);
        // the material's Render Face does not cull its shadow: a front-culled material casts from either side
        glass.surface.cull = rn::RenderFace::Back;
        const std::uint32_t front_culled = probe.material(glass);
        JAGE_CHECK(probe.run(front_culled, rn::ShadowCastingMode::On, false).texels == on.texels && probe.run(front_culled, rn::ShadowCastingMode::On, true).texels == on.texels);
        // Render Face Both casts from either side
        glass.surface.cull = rn::RenderFace::Both;
        const std::uint32_t both = probe.material(glass);
        JAGE_CHECK(probe.run(both, rn::ShadowCastingMode::On, true).texels == on.texels);
    }
    // shaders without a shadow caster pass cast no shadow
    {
        rn::MaterialAsset m;
        m.shader = "SimpleLit";
        const auto lit = probe.run(probe.material(m), rn::ShadowCastingMode::On, false);
        JAGE_CHECK(lit.texels > 1000);
        m.shader = "Unlit";      // Unlit and Baked Lit cast no shadow
        JAGE_CHECK(probe.run(probe.material(m), rn::ShadowCastingMode::On, false).texels == 0);
        m.shader = "BakedLit";
        JAGE_CHECK(probe.run(probe.material(m), rn::ShadowCastingMode::On, false).texels == 0);
        m.shader = "Unlit";
        m.surface.surface = rn::SurfaceType::Transparent;
        JAGE_CHECK(probe.run(probe.material(m), rn::ShadowCastingMode::ShadowsOnly, false).texels == 0);
    }
    JAGE_CHECK(probe.issues.empty());
}

// Bug: a device an earlier renderer had used put the next one's white texture at another bindless index, and "no texture" read whatever sat at index 0.
JAGE_TEST(urpshadersgpu, the_alpha_clip_shadow_probe_counts_the_same_texels_on_a_device_an_earlier_renderer_used_as_on_a_fresh_one) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    // alpha clipped casters with a missing base map, a clear one and a half clear one, under an opaque and a see-through _BaseColor
    auto texels = [](rn::Renderer& renderer) {
        ShadowProbe probe(renderer);
        rn::MaterialAsset glass;
        glass.shader = "Lit";
        glass.surface.surface = rn::SurfaceType::Transparent;
        glass.surface.alpha_clip = true;
        glass.surface.cutoff = 0.5f;
        std::vector<std::size_t> counts;
        for (const float alpha : {1.0f, 0.3f}) {
            glass.surface.base_color = {0.2f, 0.5f, 1.0f, alpha};
            for (const char* map : {"", "clear", "half"}) {
                glass.textures.clear();
                if (map[0] != 0) glass.textures["_BaseMap"] = map;
                counts.push_back(probe.run(probe.material(glass), rn::ShadowCastingMode::On, false).texels);
            }
        }
        JAGE_CHECK(probe.issues.empty());
        return counts;
    };
    std::vector<std::size_t> fresh;
    {
        std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("urp-shader-tests", true);
        rn::Renderer renderer(*device);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        fresh = texels(renderer);
    }
    JAGE_CHECK(fresh.size() == 6 && fresh[0] > 1000 && fresh[1] == 0 && fresh[2] > 100 && fresh[3] == 0 && fresh[4] == 0 && fresh[5] == 0);
    // a device whose first renderer is gone, its entries released, and whose freed bindless entries other textures took, a see-through one at index 0 among them
    std::unique_ptr<jage::rhi::Device> used = jage::test::try_create_native_device("urp-shader-tests", true);
    {
        rn::Renderer first(*used);
        std::string error;
        JAGE_CHECK(first.init(error));
    }
    for (std::uint32_t f = 0; f <= used->frames_in_flight(); ++f) { used->begin_frame(); used->end_frame(); }
    rn::Renderer other(*used);
    std::string error;
    JAGE_CHECK(other.init(error));
    const std::uint8_t clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < 64; ++i) (void)other.textures().add_rgba8("see-through-" + std::to_string(i), 1, 1, clear, false, jage::rhi::BindlessResidency::Global);
    rn::Renderer second(*used);
    JAGE_CHECK(second.init(error));
    JAGE_CHECK(texels(second) == fresh);
}

JAGE_TEST(urpshadersgpu, simple_lit_clips_on_the_same_alpha_in_every_pass) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["clear"] = [] { jage::assets::Image i; i.width = i.height = 4; i.pixels.assign(64, 255); for (std::size_t p = 3; p < 64; p += 4) i.pixels[p] = 0; return i; }();
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t plane = renderer.meshes().add_primitive("dn-plane", rn::make_plane(6, 1));
    const std::uint32_t cube = renderer.meshes().add_primitive("dn-cube", rn::make_cube(1));
    rn::AmbientOcclusionSettings strong;
    strong.intensity = 3; strong.radius = 0.5f; strong.temporal = false;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(strong));
    rn::MaterialAsset ground;
    ground.shader = "Lit";
    const std::uint32_t ground_mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "dn-ground", ground, load, issues);
    // Simple Lit, smoothness in the base alpha: every pass clips on the forward alpha (base map times _BaseColor)
    rn::MaterialAsset ghost;
    ghost.shader = "SimpleLit";
    ghost.surface.alpha_clip = true;
    ghost.surface.smoothness_channel = rn::SmoothnessChannel::AlbedoAlpha;
    ghost.surface.smoothness = 1;
    ghost.textures["_BaseMap"] = "clear";
    const std::uint32_t ghost_mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "dn-ghost", ghost, load, issues);
    auto render = [&](bool with_cube, std::uint32_t debug, std::vector<std::uint8_t>& out) {
        QuadScene qs;
        qs.make_camera({0, 1.5f, 3}, rn::quat_from_euler_degrees(-25, 0, 0), {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, plane, ground_mat);
        if (with_cube) (void)qs.add(renderer, {0, 0.5f, 0}, cube, ghost_mat);
        rn::RenderSettings s = small_settings();
        s.debug_view = debug;
        JAGE_CHECK(renderer.render_to_image(qs.world, s, out, error) && renderer.stats().depth_normals);
    };
    std::vector<std::uint8_t> bare, ghosted, bare_ao, ghosted_ao;
    render(false, 0, bare);
    render(true, 0, ghosted);
    // the forward pass clips the cube: nothing is brighter than the bare ground, only the depth-normals occlusion darkens
    std::size_t brighter = 0;
    for (std::size_t i = 0; i < bare.size(); ++i) if (ghosted[i] > bare[i] + 12) ++brighter;  // the occlusion's tint moves a channel by a few steps
    JAGE_CHECK(brighter == 0);
    render(false, 9, bare_ao);
    render(true, 9, ghosted_ao);
    std::size_t darker = 0;
    for (std::size_t i = 0; i < bare_ao.size(); i += 4) if (ghosted_ao[i] + 8 < bare_ao[i]) ++darker;
    if (darker != 0) std::printf("    occluded pixels %zu\n", darker);
    JAGE_CHECK(darker == 0);
    JAGE_CHECK(issues.empty());
    // the shadow caster clips the same way: the clear plane casts nothing, an opaque base map casts in full
    ShadowProbe probe(sh.renderer());
    rn::MaterialAsset caster = ghost;
    JAGE_CHECK(probe.run(probe.material(caster), rn::ShadowCastingMode::On, false).texels == 0);
    caster.textures.erase("_BaseMap");
    JAGE_CHECK(probe.run(probe.material(caster), rn::ShadowCastingMode::On, false).texels > 1000);
    JAGE_CHECK(probe.issues.empty());
}

JAGE_TEST(urpshadersgpu, material_assets_name_missing_textures_and_set_texture_keywords) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const jage::assets::Image grey = solid_image(4, 0.5f, 0.5f, 0.5f, 1);
    const rn::MaterialTextureLoader load = [&grey](const std::string& ref, jage::assets::Image& img) { if (ref == "missing.png") return false; img = grey; return true; };
    std::vector<std::string> issues;
    rn::MaterialAsset a;
    a.shader = "Lit";
    a.surface.detail_albedo_scale = 2;
    a.textures["_DetailAlbedoMap"] = "detail.png";
    a.textures["_ParallaxMap"] = "height.png";
    a.textures["_ClearCoatMap"] = "coat.png";
    a.textures["_BaseMap"] = "missing.png";
    const rn::GpuMaterial* r = renderer.materials().record(rn::add_material_asset(renderer.materials(), renderer.textures(), "detailed", a, load, issues));
    JAGE_CHECK(r != nullptr && (r->flags & (rn::kDetail | rn::kDetailScaled)) == (rn::kDetail | rn::kDetailScaled) && r->parallax_map != 0 && r->clear_coat_map == 0 && r->base_map == 0);  // Lit reads no clear coat map
    JAGE_CHECK(issues.size() == 1 && issues[0].find("_BaseMap") != std::string::npos);
    // texture arrays: layers of another size resampled, a full mip chain
    std::vector<jage::assets::Image> layers = {solid_image(16, 1, 0, 0, 1), solid_image(4, 0, 1, 0, 1)};
    JAGE_CHECK(renderer.textures().add_array("array", layers, true) != 0 && renderer.textures().size("array")[0] == 16 && renderer.textures().mip_count("array") == 5);
    // material textures upload their mip chain; Generate Mipmap off uploads mip 0 alone
    const rn::MaterialTextureLoader load16 = [](const std::string&, jage::assets::Image& img) { img = solid_image(16, 0.5f, 0.5f, 0.5f, 1); return true; };
    const rn::MaterialTextureImportLoader imports = [](const std::string& ref, rn::MaterialTextureImport& out) { if (ref != "flat.png") return false; out.mips.enabled = false; return true; };
    rn::MaterialAsset mipped;
    mipped.shader = "Lit";
    mipped.textures["_BaseMap"] = "mipped.png";
    mipped.textures["_BumpMap"] = "flat.png";
    issues.clear();
    JAGE_CHECK(rn::add_material_asset(renderer.materials(), renderer.textures(), "mipped", mipped, load16, issues, {}, imports) != 0xFFFFFFFFu && issues.empty());
    JAGE_CHECK(renderer.textures().mip_count("mipped.png") == 5 && renderer.textures().mip_count("flat.png") == 1);
    // a derivation's container uploads every mip
    std::vector<jage::assets::Image> chain = jage::assets::build_mips(solid_image(8, 1, 0, 0, 1), jage::assets::TextureRole::Color, 0);
    jage::assets::TextureBlob blob;
    blob.format = jage::rhi::Format::RGBA8Srgb; blob.width = blob.height = 8; blob.srgb = true;
    for (const jage::assets::Image& m : chain) blob.mips.push_back(jage::assets::TextureMip{m.width, m.height, m.pixels});
    JAGE_CHECK(renderer.textures().add_blob("blob", blob) != 0 && renderer.textures().mip_count("blob") == 4);
}

// a material texture samples with its own sampler state: wrap, filter, mip bias and the project's aniso rule
JAGE_TEST(urpshadersgpu, material_textures_use_their_own_filter_wrap_and_mip_bias) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    // images: red | green halves (2 x 2 and 64 x 64), a black and white checker of 8-texel blocks
    auto halves = [](std::uint32_t size) {
        jage::assets::Image img = solid_image(size, 1, 0, 0, 1);
        for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = size / 2; x < size; ++x) { std::uint8_t* px = &img.pixels[(static_cast<std::size_t>(y) * size + x) * 4]; px[0] = 0; px[1] = 255; }
        return img;
    };
    jage::assets::Image checker = solid_image(64, 0, 0, 0, 1);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) if (((x / 8) + (y / 8)) % 2 == 0) { std::uint8_t* px = &checker.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4]; px[0] = px[1] = px[2] = 255; }
    const rn::MaterialTextureLoader load = [&](const std::string& ref, jage::assets::Image& img) {
        if (ref.rfind("halves64", 0) == 0) img = halves(64);
        else if (ref.rfind("halves2", 0) == 0) img = halves(2);
        else img = checker;
        img.srgb = true;
        return true;
    };
    const rn::MaterialTextureImportLoader import = [](const std::string& ref, rn::MaterialTextureImport& out) {
        if (ref.find("-clamp") != std::string::npos) out.sampler.wrap_u = out.sampler.wrap_v = out.sampler.wrap_w = jage::assets::TextureWrap::Clamp;
        if (ref.find("-point") != std::string::npos) out.sampler.filter = jage::assets::TextureFilter::Point;
        if (ref.find("-bias") != std::string::npos) out.sampler.mip_bias = 4;
        if (ref.find("-trilinear") != std::string::npos) out.sampler.filter = jage::assets::TextureFilter::Trilinear;
        return true;
    };
    std::vector<std::string> issues;
    auto material = [&](const std::string& texture, float tiling) {
        rn::MaterialAsset m;
        m.shader = "Unlit";
        m.surface.base_map_st = {tiling, 1, 0, 0};
        m.textures["_BaseMap"] = texture;
        return rn::add_material_asset(renderer.materials(), renderer.textures(), "sampler-" + texture, m, load, issues, {}, import);
    };
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("sampler-quad", q.vertices, q.indices);
    auto draw = [&](std::uint32_t mat, const sc::Quat& rot, const rn::RenderSettings& settings, std::vector<std::uint8_t>& img) {
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat, rot);
        JAGE_CHECK(renderer.render_to_image(qs.world, settings, img, error));
    };
    auto count = [](const std::vector<std::uint8_t>& img, auto pred) { std::size_t n = 0; for (std::size_t i = 0; i < img.size(); i += 4) n += pred(img[i], img[i + 1], img[i + 2]) ? 1 : 0; return n; };
    auto red = [](int r, int g, int b) { return r > 200 && g < 40 && b < 40; };
    auto green = [](int r, int g, int b) { return g > 200 && r < 40 && b < 40; };
    std::vector<std::uint8_t> a, b;
    // Repeat against Clamp at u 0..2: repeating shows both halves twice, clamping stretches the green edge
    draw(material("halves64-repeat.png", 2), {}, small_settings(), a);
    draw(material("halves64-clamp.png", 2), {}, small_settings(), b);
    const std::size_t ar = count(a, red), ag = count(a, green), br = count(b, red), bg = count(b, green);
    std::printf("    repeat: %zu red %zu green; clamp: %zu red %zu green\n", ar, ag, br, bg);
    JAGE_CHECK(ar > 100 && ag > 100 && std::max(ar, ag) < 2 * std::min(ar, ag) && br > 100 && bg > 2 * br);
    // Point against Bilinear magnifying a 2 x 2 texture: Bilinear blends the halves, Point keeps them pure
    draw(material("halves2-bilinear.png", 1), {}, small_settings(), a);
    draw(material("halves2-point.png", 1), {}, small_settings(), b);
    auto blended = [](int r, int g, int bl) { return r > 60 && g > 60 && bl < 40; };
    std::printf("    blended texels: bilinear %zu, point %zu\n", count(a, blended), count(b, blended));
    JAGE_CHECK(count(a, blended) > 100 && count(b, blended) == 0);
    // the mip bias: +4 levels turns the minified checker grey; without Capabilities::sampler_lod_bias the images stay equal
    const bool bias_supported = sh.device->capabilities().sampler_lod_bias;
    draw(material("checker-unbiased.png", 1), {}, small_settings(), a);
    draw(material("checker-bias.png", 1), {}, small_settings(), b);
    auto white_px = [](int r, int g, int bl) { return r > 225 && g > 225 && bl > 225; };  // the checker's white blocks (the clear colour is black)
    std::printf("    white pixels: unbiased %zu, biased %zu\n", count(a, white_px), count(b, white_px));
    if (bias_supported) JAGE_CHECK(count(a, white_px) > 300 && count(a, white_px) > 4 * count(b, white_px));
    else JAGE_CHECK(count(a, white_px) == count(b, white_px));
    // the quality rule on a quad tilted away: anisotropic filtering (Forced On: 9) keeps the far checker sharper
    const sc::Quat tilt = rn::quat_from_euler_degrees(-78, 0, 0);
    const std::uint32_t tilted = material("checker-trilinear.png", 4);
    rn::RenderSettings enable = small_settings(), force = small_settings();
    force.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    std::vector<std::uint8_t> c;
    draw(tilted, tilt, enable, a);
    draw(tilted, tilt, force, b);
    draw(tilted, tilt, enable, c);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < a.size(); ++i) differ += a[i] != b[i] ? 1 : 0;
    std::printf("    anisotropic filtering changed %zu channel values\n", differ);
    JAGE_CHECK(differ > 50 && a == c && renderer.textures().anisotropic_filtering() == jage::assets::AnisotropicFiltering::Enable);
    JAGE_CHECK(issues.empty());
}

// a new game's slanted plane filters anisotropically on the high and medium tiers; the low tier and an explicit level keep the texture's own
JAGE_TEST(urpshadersgpu, a_new_projects_slanted_plane_filters_anisotropically_except_on_the_low_tier) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    namespace as = jage::assets;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(project.open(JAGE_SOURCE_ROOT "/templates/game", error));
    const auto rule = [&](std::string_view tier, const char* family, const jage::core::json::Value& settings) {
        rn::QualityRequest q;
        q.project_settings = &settings;
        q.profile = family == std::string_view("mobile") ? "mobile" : "desktop";
        q.family = family;
        q.tier = tier;
        const rn::QualityResolution r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty());
        return r.settings.anisotropic_filtering;
    };
    jage::core::json::Value own = project.settings();
    jage::core::json::Value block{jage::core::json::Object{}};
    block.set("anisotropic_filtering", jage::core::json::Value("enable"));
    own.set("renderer", block);
    const as::AnisotropicFiltering high = rule("", "desktop", project.settings()), low = rule("", "mobile", project.settings());
    JAGE_CHECK(high == as::AnisotropicFiltering::ForceEnable && rule("medium", "desktop", project.settings()) == high);
    JAGE_CHECK(low == as::AnisotropicFiltering::Enable && rule("deck", "desktop", project.settings()) == low && rule("high", "desktop", own) == low);

    as::Image checker = solid_image(64, 0, 0, 0, 1);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x)
            if (((x / 8) + (y / 8)) % 2 == 0) std::fill_n(&checker.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4], 3, std::uint8_t{255});
    const rn::MaterialTextureLoader load = [&](const std::string&, as::Image& img) { img = checker; img.srgb = true; return true; };
    const rn::MaterialTextureImportLoader import = [](const std::string& ref, rn::MaterialTextureImport& out) { if (ref.find("16") != std::string::npos) out.sampler.aniso = 16; return true; };
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad quad = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("slanted-plane", quad.vertices, quad.indices);
    const auto draw = [&](const char* texture, as::AnisotropicFiltering filtering, std::vector<std::uint8_t>& img) {
        rn::MaterialAsset m;
        m.shader = "Unlit";
        m.surface.base_map_st = {4, 4, 0, 0};
        m.textures["_BaseMap"] = texture;
        std::vector<std::string> issues;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), std::string("slanted-") + texture, m, load, issues, {}, import);
        rn::RenderSettings s = small_settings();
        s.anisotropic_filtering = filtering;
        QuadScene qs;
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, mesh, mat, rn::quat_from_euler_degrees(-78, 0, 0));
        JAGE_CHECK(issues.empty() && renderer.render_to_image(qs.world, s, img, error));
        rn::MaterialTextureImport imported;
        (void)import(texture, imported);
        return as::effective_anisotropy(imported.sampler, renderer.textures().anisotropic_filtering());
    };
    std::vector<std::uint8_t> forced, own_level, forced16, own_level16;
    const std::uint32_t l_high = draw("slant.png", high, forced), l_low = draw("slant.png", low, own_level);
    const std::uint32_t l16_high = draw("slant16.png", high, forced16), l16_low = draw("slant16.png", low, own_level16);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < forced.size(); ++i) differ += forced[i] != own_level[i] ? 1 : 0;
    std::printf("    level: high %u, low %u; a texture of level 16: high %u, low %u; the tiers differ in %zu channel values\n", l_high, l_low, l16_high, l16_low, differ);
    JAGE_CHECK(l_high == 9 && l_low == 1 && l16_high == 16 && l16_low == 16);
    JAGE_CHECK(differ > 50 && forced16 == own_level16);
}

// Worlds are identities: the extractor's chunk cache and renderer state keyed by entity ids belong to one world.
JAGE_TEST(urpshadersgpu, worlds_rendered_alternately_and_recreated_at_the_same_address_render_correctly) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const rn::MaterialTextureLoader none = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t mesh = renderer.meshes().add_vertices("world-quad", q.vertices, q.indices);
    std::uint32_t mats[2];
    const float colours[2][3] = {{1, 0, 0}, {0, 1, 0}};
    for (int i = 0; i < 2; ++i) {
        rn::MaterialAsset m;
        m.shader = "Unlit";
        m.surface.base_color = {colours[i][0], colours[i][1], colours[i][2], 1};
        mats[i] = rn::add_material_asset(renderer.materials(), renderer.textures(), i == 0 ? "world-red" : "world-green", m, none, issues);
    }
    auto build = [&](QuadScene& qs, int colour, float x) {
        qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
        qs.next = 9000 + 100u * static_cast<std::uint64_t>(colour);  // asset ids bind renderer-wide: each colour has its own, the entity ids still repeat
        return qs.add(renderer, {x, 0, 0}, mesh, mats[colour]);
    };
    auto draw = [&](QuadScene& qs, std::vector<std::uint8_t>& img) { JAGE_CHECK(renderer.render_to_image(qs.world, small_settings(), img, error)); };
    // two live worlds with identical layouts, rendered alternately through one renderer
    {
        QuadScene a, b;
        (void)build(a, 0, 0);
        (void)build(b, 1, 0);
        std::vector<std::uint8_t> first_a, first_b, img;
        for (int round = 0; round < 3; ++round) {
            draw(a, img);
            if (round == 0) first_a = img;
            JAGE_CHECK(close_to(pixel(img, 64, 32, 32), colours[0], 2, "world a") && img == first_a);
            draw(b, img);
            if (round == 0) first_b = img;
            JAGE_CHECK(close_to(pixel(img, 64, 32, 32), colours[1], 2, "world b") && img == first_b);
        }
        JAGE_CHECK(first_a != first_b);
    }
    // a world destroyed and another constructed in its storage: same addresses, same versions, other content
    alignas(QuadScene) unsigned char storage[sizeof(QuadScene)];
    const std::uint64_t switches = renderer.world_switches();
    std::uint64_t last_id = 0;
    for (int round = 0; round < 6; ++round) {
        QuadScene* qs = new (storage) QuadScene;
        const int colour = round % 2;
        (void)build(*qs, colour, 0);
        JAGE_CHECK(qs->world.id() != last_id);
        last_id = qs->world.id();
        std::vector<std::uint8_t> img;
        draw(*qs, img);
        JAGE_CHECK(close_to(pixel(img, 64, 32, 32), colours[colour], 2, "recreated world"));
        qs->~QuadScene();
    }
    JAGE_CHECK(renderer.world_switches() == switches + 6);
    // motion vectors read the previous matrix of the same world only: a new world's first frame has none
    {
        QuadScene a;
        const jage::ecs::Entity ea = build(a, 0, -0.5f);
        std::vector<std::uint8_t> img;
        draw(a, img);
        a.world.get<jage::scene::Transform>(ea)->position.x = 0.5f;
        a.world.advance_tick();
        draw(a, img);
        std::size_t moved = 0;
        for (const rn::GpuInstance& gi : renderer.instances()) if (std::memcmp(gi.prev_world, gi.world, sizeof gi.world) != 0) ++moved;
        JAGE_CHECK(moved >= 1);  // the same world: the previous frame's matrix
        QuadScene b;
        const jage::ecs::Entity eb = build(b, 1, 1.0f);
        JAGE_CHECK(eb == ea);
        draw(b, img);
        std::size_t instances = 0, stale = 0;
        for (const rn::Bucket& bucket : renderer.buckets())
            for (std::uint32_t k = 0; k < bucket.instance_count; ++k) { const rn::GpuInstance gi = renderer.drawn_record(bucket, k); ++instances; if (std::memcmp(gi.prev_world, gi.world, sizeof gi.world) != 0) ++stale; }
        JAGE_CHECK(instances >= 1 && stale == 0);
        // and it moves against its own history afterwards
        b.world.get<jage::scene::Transform>(eb)->position.x = 0.0f;
        b.world.advance_tick();
        draw(b, img);
        moved = 0;
        for (const rn::GpuInstance& gi : renderer.instances()) if (std::memcmp(gi.prev_world, gi.world, sizeof gi.world) != 0) ++moved;
        JAGE_CHECK(moved >= 1);
    }
    JAGE_CHECK(issues.empty());
}

namespace {
// a plane under a point light 2 above its centre, the flat ambient black: the light's response alone
void render_under_point_light(rn::Renderer& renderer, std::uint32_t plane, std::uint32_t material, std::vector<std::uint8_t>& out) {
    TopDown td({0, 0, 0, 1});
    (void)td.qs.add(renderer, {0, 0, 0}, plane, material);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity e = td.qs.world.create(types);
    td.qs.world.get<jage::scene::Transform>(e)->position = {0, 2, 0};
    rn::Light* l = td.qs.world.get<rn::Light>(e);
    l->kind = rn::LightKind::Point; rn::set_reference_intensity(*l, 3); l->range = 10; l->shadows = false;
    td.qs.world.advance_tick();
    std::string error;
    JAGE_CHECK(renderer.render_to_image(td.qs.world, center_settings(), out, error));
}
}  // namespace

// F0 is bounded to 0..1 before the coat's conversion, so a metallic value above 1 shades as metallic 1
JAGE_TEST(urpshadersgpu, a_clear_coat_over_metallic_above_one_shades_as_metallic_one) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const rn::MaterialTextureLoader load = [](const std::string&, jage::assets::Image&) { return false; };
    std::vector<std::string> issues;
    const std::uint32_t plane = renderer.meshes().add_primitive("coat-metal-plane", rn::make_plane(6, 1));
    // a black metal: F0 = lerp(0.04, 0, metallic) is 0 at 1 and -0.02 at 1.5
    rn::MaterialAsset coat;
    coat.shader = "ComplexLit";
    coat.surface.base_color = {0, 0, 0, 1};
    coat.surface.smoothness = 0.3f;
    coat.surface.clear_coat = true;
    coat.surface.clear_coat_mask = 1;
    coat.surface.clear_coat_smoothness = 0.5f;
    coat.surface.metallic = 1;
    std::vector<std::uint8_t> at_one, above_one;
    render_under_point_light(renderer, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "coat-metal-1", coat, load, issues), at_one);
    coat.surface.metallic = 1.5f;
    render_under_point_light(renderer, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "coat-metal-1.5", coat, load, issues), above_one);
    const std::uint8_t* one = centre(at_one);
    const std::uint8_t* above = centre(above_one);
    std::printf("    coat over metallic 1: %u %u %u, over 1.5: %u %u %u\n", one[0], one[1], one[2], above[0], above[1], above[2]);
    JAGE_CHECK(one[0] > 8);  // the coat's lobe lights the black metal
    std::size_t apart = 0;
    for (std::size_t i = 0; i < at_one.size(); ++i) if (std::abs(static_cast<int>(at_one[i]) - static_cast<int>(above_one[i])) > 1) ++apart;
    JAGE_CHECK(at_one.size() == above_one.size() && apart == 0);
    JAGE_CHECK(issues.empty());
}

// A normal map's z is rebuilt from its scaled x and y; the stored blue channel is not read
JAGE_TEST(urpshadersgpu, a_normal_map_shades_with_z_rebuilt_from_x_and_y) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    auto flat = [](std::uint8_t b) { jage::assets::Image i; i.width = i.height = 4; i.srgb = false; for (int k = 0; k < 16; ++k) { i.pixels.push_back(192); i.pixels.push_back(128); i.pixels.push_back(b); i.pixels.push_back(255); } return i; };
    // x 0.506, y 0.004: z 0.862 from the unit length, where the stored blue says 0.004 or 0.96
    std::map<std::string, jage::assets::Image> images{{"low", flat(129)}, {"high", flat(250)}};
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    const std::uint32_t plane = renderer.meshes().add_primitive("normal-z-plane", rn::make_plane(6, 1));
    rn::MaterialAsset lit;
    lit.shader = "Lit";
    lit.surface.base_color = {0.6f, 0.6f, 0.6f, 1};
    lit.surface.smoothness = 0;
    std::vector<std::uint8_t> plain, low, high;
    render_under_point_light(renderer, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "normal-z-plain", lit, load, issues), plain);
    lit.textures["_BumpMap"] = "low";
    render_under_point_light(renderer, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "normal-z-low", lit, load, issues), low);
    lit.textures["_BumpMap"] = "high";
    render_under_point_light(renderer, plane, rn::add_material_asset(renderer.materials(), renderer.textures(), "normal-z-high", lit, load, issues), high);
    std::printf("    centre flat %u, stored blue 129: %u, 250: %u\n", centre(plain)[0], centre(low)[0], centre(high)[0]);
    JAGE_CHECK(std::abs(static_cast<int>(centre(plain)[0]) - static_cast<int>(centre(low)[0])) > 4);  // the map leans the normal off the light
    JAGE_CHECK(low == high);
    JAGE_CHECK(issues.empty());
}

namespace {
// Records nothing after the opaques: the opaque copy then comes from a pass of its own
struct NothingAfterOpaques final : rn::RendererFeature {
    std::string_view name() const noexcept override { return "nothing-after-opaques"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
    bool requires_motion_depth() const noexcept override { return false; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override { (void)frame; }
};
}  // namespace

// At 4x MSAA the opaque copy resolved at the end of the opaques' pass gives the distortion the same pixels as the copy's own resolve pass
JAGE_TEST(urpshadersgpu, the_opaque_copy_resolved_in_the_opaques_pass_matches_its_own_pass) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    jage::assets::Image ck;
    ck.width = ck.height = 32;
    ck.pixels = rn::make_checker(32, 4);
    jage::assets::Image bumps;
    bumps.width = bumps.height = 16;
    bumps.pixels.resize(16 * 16 * 4);
    for (std::uint32_t i = 0; i < 16 * 16; ++i) { const float a = static_cast<float>(i % 16) / 16.0f * 6.2831853f; bumps.pixels[i * 4] = static_cast<std::uint8_t>(128 + 100 * std::sin(a)); bumps.pixels[i * 4 + 1] = 128; bumps.pixels[i * 4 + 2] = 230; bumps.pixels[i * 4 + 3] = 255; }
    const rn::MaterialTextureLoader load = [&](const std::string& ref, jage::assets::Image& img) { if (ref == "rcp-checker") { img = ck; return true; } if (ref == "rcp-bumps") { img = bumps; return true; } return false; };
    std::vector<std::string> issues;
    rn::MaterialAsset wall;
    wall.shader = "Unlit";
    wall.surface.cull = rn::RenderFace::Both;
    wall.textures["_BaseMap"] = "rcp-checker";
    const std::uint32_t m_wall = rn::add_material_asset(renderer.materials(), renderer.textures(), "rcp-wall", wall, load, issues);
    rn::MaterialAsset lens;
    lens.shader = "ParticlesUnlit";
    lens.particle.surface = rn::SurfaceType::Transparent;
    lens.particle.preserve_specular = false;
    lens.particle.base_color = {1, 0, 0, 0.5f};
    lens.particle.distortion = true;
    lens.particle.distortion_blend = 0.5f;
    lens.particle.distortion_strength = 4;
    lens.textures["_BumpMap"] = "rcp-bumps";
    const std::uint32_t m_lens = rn::add_material_asset(renderer.materials(), renderer.textures(), "rcp-lens", lens, load, issues);
    // the low profile (the GL classes) has no distortion: a glass graph shows its opaque copy there
    const std::uint32_t m_front = renderer.low_profile() ? rn::test::add_graph_fixture(renderer, "rcp-glass", "glass", issues) : m_lens;
    const std::uint32_t plane = renderer.meshes().add_primitive("rcp-plane", rn::make_plane(6, 1));
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("rcp-quad", q.vertices, q.indices);
    QuadScene qs;
    qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
    qs.world.get<rn::Camera>(qs.camera)->msaa = 4;
    (void)qs.add(renderer, {0, 0, -0.5f}, plane, m_wall, rn::quat_from_euler_degrees(90, 0, 0));
    (void)qs.add(renderer, {0, 0, 0.3f}, quad, m_front);
    rn::RenderSettings s = small_settings();
    s.msaa = 4;
    s.requires_opaque_texture = true;
    s.opaque_downsampling = 0;
    std::vector<std::uint8_t> in_pass, own_pass;
    JAGE_CHECK(renderer.render_to_image(qs.world, s, in_pass, error) && renderer.stats().opaque_texture && renderer.stats().opaque_resolved_in_pass);
    renderer.add_feature(std::make_unique<NothingAfterOpaques>());
    qs.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(qs.world, s, own_pass, error) && renderer.stats().opaque_texture && !renderer.stats().opaque_resolved_in_pass);
    (void)renderer.remove_feature("nothing-after-opaques");
    JAGE_CHECK(!in_pass.empty() && in_pass == own_pass);
    if (renderer.low_profile()) JAGE_CHECK(red_spread(in_pass, 64, 16, 48) > 64);  // the glass shows the resolved checker
}

namespace {
// Draws into the camera colour after the sky, as the clouds' composite does, and nothing else: the last writer before the copies
struct ColourAfterSky final : rn::RendererFeature {
    std::string_view name() const noexcept override { return "colour-after-sky"; }
    rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingSkybox; }
    bool requires_motion_depth() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        jage::rendergraph::PassDesc p;
        p.name = "colour-after-sky";
        jage::rendergraph::PassAttachment a;
        a.texture = frame.color;
        a.load = jage::rhi::LoadOp::Load;
        a.store = jage::rhi::StoreOp::Store;
        p.colors = {a};
        p.execute = [](jage::rendergraph::PassContext&) {};
        (void)frame.graph.add_pass(std::move(p));
    }
};
}  // namespace

// The frame graph folds the opaque copy's resolve pass into the last pass that drew into the colour before it: the same pixels with and without the fold
JAGE_TEST(urpshadersgpu, the_graph_folds_the_opaque_copys_resolve_into_the_last_writer) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    jage::assets::Image ck;
    ck.width = ck.height = 32;
    ck.pixels = rn::make_checker(32, 4);
    const rn::MaterialTextureLoader load = [&](const std::string& ref, jage::assets::Image& img) { if (ref == "rfl-checker") { img = ck; return true; } return false; };
    std::vector<std::string> issues;
    rn::MaterialAsset wall;
    wall.shader = "Unlit";
    wall.surface.cull = rn::RenderFace::Both;
    wall.textures["_BaseMap"] = "rfl-checker";
    const std::uint32_t m_wall = rn::add_material_asset(renderer.materials(), renderer.textures(), "rfl-wall", wall, load, issues);
    rn::MaterialAsset lens;
    lens.shader = "ParticlesUnlit";
    lens.particle.surface = rn::SurfaceType::Transparent;
    lens.particle.preserve_specular = false;
    lens.particle.base_color = {1, 0, 0, 0.5f};
    lens.particle.distortion = true;
    lens.particle.distortion_blend = 0.5f;
    const std::uint32_t m_lens = rn::add_material_asset(renderer.materials(), renderer.textures(), "rfl-lens", lens, load, issues);
    // the low profile (the GL classes) has no distortion: a glass graph shows its opaque copy there
    const std::uint32_t m_front = renderer.low_profile() ? rn::test::add_graph_fixture(renderer, "rfl-glass", "glass", issues) : m_lens;
    const std::uint32_t plane = renderer.meshes().add_primitive("rfl-plane", rn::make_plane(6, 1));
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, 2, 2, full, full, 0, white);
    const std::uint32_t quad = renderer.meshes().add_vertices("rfl-quad", q.vertices, q.indices);
    QuadScene qs;
    qs.make_camera({0, 0, 4}, {}, {0, 0, 0, 1});
    qs.world.get<rn::Camera>(qs.camera)->msaa = 4;
    (void)qs.add(renderer, {0, 0, -0.5f}, plane, m_wall, rn::quat_from_euler_degrees(90, 0, 0));
    (void)qs.add(renderer, {0, 0, 0.3f}, quad, m_front);
    rn::RenderSettings s = small_settings();
    s.msaa = 4;
    s.requires_opaque_texture = true;
    s.opaque_downsampling = 0;
    renderer.add_feature(std::make_unique<ColourAfterSky>());
    std::vector<std::uint8_t> folded, kept;
    JAGE_CHECK(renderer.render_to_image(qs.world, s, folded, error) && renderer.stats().opaque_texture && !renderer.stats().opaque_resolved_in_pass && renderer.stats().folded_resolves == 1);
    renderer.set_fold_resolves(false);
    qs.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(qs.world, s, kept, error) && renderer.stats().opaque_texture && renderer.stats().folded_resolves == 0);
    renderer.set_fold_resolves(true);
    (void)renderer.remove_feature("colour-after-sky");
    JAGE_CHECK(!folded.empty() && folded == kept);
    if (renderer.low_profile()) JAGE_CHECK(red_spread(folded, 64, 16, 48) > 64);  // the glass shows the resolved checker
}

// Every built-in shader in the engine's registry is either loadable as a material/skybox shader or a dedicated internal program.
JAGE_TEST(urpshaders, every_builtin_shader_name_is_in_the_material_shader_list_or_internal) {
    rn::link_material_types();
    const std::span<const rn::EngineShader> registry = rn::engine_shaders();
    const std::span<const std::string_view> listed = rn::material_shaders();
    auto in_list = [&](std::string_view name) { return std::find(listed.begin(), listed.end(), name) != listed.end(); };
    std::size_t materials = 0, skies = 0, internals = 0;
    for (const rn::EngineShader& entry : registry) {
        JAGE_CHECK(rn::material_family(entry.name) == entry.family);
        JAGE_CHECK(rn::SkyboxMaterial::is_skybox_shader(entry.name) == (entry.kind == rn::EngineShaderKind::Skybox));
        JAGE_CHECK(rn::Renderer::program_of(entry.name) == entry.program);
        if (entry.kind == rn::EngineShaderKind::Internal) {
            ++internals;
            JAGE_CHECK(!in_list(entry.name) && entry.program != 0);
            continue;
        }
        if (entry.kind == rn::EngineShaderKind::Skybox) ++skies; else ++materials;
        JAGE_CHECK(in_list(entry.name));
        json::Value doc(json::Object{{"format", json::Value("jage-material")}, {"version", json::Value(1)}, {"name", json::Value("probe")}, {"shader", json::Value(std::string(entry.name))}, {"properties", json::Value(json::Object{})}, {"textures", json::Value(json::Object{})}});
        rn::MaterialAsset a;
        std::string err;
        JAGE_CHECK(a.from_json(doc, err) && a.family() == entry.family);
        rn::ShaderByName found;
        JAGE_CHECK(rn::find_shader(entry.name, found) && found.library == entry.name);
        if (entry.family != rn::MaterialFamily::Decal) {
            const rn::RuntimeMaterial rt(entry.name);
            JAGE_CHECK(rt.shader() == entry.name && rt.is_skybox() == (entry.kind == rn::EngineShaderKind::Skybox));
        }
    }
    JAGE_CHECK(materials + skies == listed.size() && skies == 4 && internals >= 5);
    for (const std::string_view legacy : {"Skybox/Procedural", "Skybox/Cubemap", "Skybox/6 Sided", "Skybox/Panoramic"}) {
        rn::ShaderByName found;
        JAGE_CHECK(!rn::find_shader(legacy, found));
    }
}

namespace {
jage::assets::Image make_solid_u16_png(std::uint32_t size, std::uint16_t r, std::uint16_t g, std::uint16_t b, std::uint16_t a) {
    jage::assets::Image src;
    src.width = src.height = size;
    src.format = jage::assets::PixelFormat::RGBA16;
    src.pixels.resize(static_cast<std::size_t>(size) * size * 8);
    const std::uint16_t px[4] = {r, g, b, a};
    for (std::size_t i = 0; i < static_cast<std::size_t>(size) * size; ++i) std::memcpy(src.pixels.data() + i * 8, px, 8);
    const std::vector<std::uint8_t> png = jage::assets::encode_png(src);
    jage::assets::Image decoded;
    std::string err;
    JAGE_CHECK(jage::assets::decode_image(png, decoded, err));
    return decoded;
}
jage::assets::Image make_solid_f32_exr(std::uint32_t size, float r, float g, float b, float a) {
    jage::assets::Image src;
    src.width = src.height = size;
    src.format = jage::assets::PixelFormat::RGBA32F;
    src.srgb = false;
    src.pixels.resize(static_cast<std::size_t>(size) * size * 16);
    const float px[4] = {r, g, b, a};
    for (std::size_t i = 0; i < static_cast<std::size_t>(size) * size; ++i) std::memcpy(src.pixels.data() + i * 16, px, 16);
    const std::vector<std::uint8_t> exr = jage::assets::encode_exr(src);
    jage::assets::Image decoded;
    std::string err;
    JAGE_CHECK(jage::assets::decode_image(exr, decoded, err));
    return decoded;
}
jage::assets::Image to_eight_twin(const jage::assets::Image& wide) {
    jage::assets::Image eight;
    std::string err;
    JAGE_CHECK(jage::assets::decode_image_rgba8(jage::assets::encode_png(wide), eight, err));
    return eight;
}
}  // namespace

// Surface loader: 16-bit colour loads as its 8-bit twin, 16-bit normal and height keep finer steps, float colour fails with one issue
JAGE_TEST(urpshadersgpu, surface_material_loads_16bit_colour_as_8bit_keeps_normal_and_height_precision_and_refuses_float) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    const jage::assets::Image col16 = make_solid_u16_png(4, 40000, 2699, 10000, 65535);
    const jage::assets::Image col8 = to_eight_twin(col16);
    // 32770 and 33020 both round to 128 in 8-bit (127.509 and 128.482) but differ by 250 steps in 16-bit
    const jage::assets::Image nrm16_a = make_solid_u16_png(4, 32770, 32768, 65535, 65535);
    const jage::assets::Image nrm16_b = make_solid_u16_png(4, 33020, 32768, 65535, 65535);
    const jage::assets::Image nrm8_a = to_eight_twin(nrm16_a);
    const jage::assets::Image nrm8_b = to_eight_twin(nrm16_b);
    const jage::assets::Image hgt16_a = make_solid_u16_png(4, 0, 32770, 0, 65535);
    const jage::assets::Image hgt16_b = make_solid_u16_png(4, 0, 33020, 0, 65535);
    jage::assets::Image hgt16_gray_a = make_solid_u16_png(4, 32770, 32770, 32770, 65535);
    jage::assets::Image hgt16_gray_b = make_solid_u16_png(4, 33020, 33020, 33020, 65535);
    hgt16_gray_a.channels = hgt16_gray_b.channels = 1;
    const jage::assets::Image hgt8_a = to_eight_twin(hgt16_a);
    const jage::assets::Image hgt8_b = to_eight_twin(hgt16_b);
    const jage::assets::Image hdr = make_solid_f32_exr(4, 0.8f, 0.4f, 0.2f, 1.0f);
    // 2x2 black-to-white ramp along v: bilinear mip 0 gives a steep colour gradient at v=0.5 under parallax shift
    jage::assets::Image grad;
    grad.width = 2; grad.height = 2; grad.format = jage::assets::PixelFormat::RGBA8; grad.srgb = false;
    grad.pixels = {0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    std::map<std::string, jage::assets::Image> images{
        {"s1379/col16.png", col16}, {"s1379/col8.png", col8},
        {"s1379/nrm16a.png", nrm16_a}, {"s1379/nrm16b.png", nrm16_b}, {"s1379/nrm8a.png", nrm8_a}, {"s1379/nrm8b.png", nrm8_b},
        {"s1379/hgt16a.png", hgt16_a}, {"s1379/hgt16b.png", hgt16_b},
        {"s1379/hgt16gray_a.png", hgt16_gray_a}, {"s1379/hgt16gray_b.png", hgt16_gray_b},
        {"s1379/hgt8a.png", hgt8_a}, {"s1379/hgt8b.png", hgt8_b},
        {"s1379/grad.png", grad}, {"s1379/hdr.exr", hdr}};
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& out) {
        const auto it = images.find(ref);
        if (it == images.end()) return false;
        out = it->second;
        return true;
    };
    const std::uint32_t plane = renderer.meshes().add_primitive("s1379-plane", rn::make_plane(6, 1));
    std::vector<std::string> issues;

    // 1. 16-bit colour map matches its 8-bit twin
    rn::MaterialAsset unlit16, unlit8;
    unlit16.shader = unlit8.shader = "Unlit";
    unlit16.surface.cull = unlit8.surface.cull = rn::RenderFace::Both;
    unlit16.textures["_BaseMap"] = "s1379/col16.png";
    unlit8.textures["_BaseMap"] = "s1379/col8.png";
    const std::uint32_t m_col16 = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-col16", unlit16, load, issues);
    const std::uint32_t m_col8 = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-col8", unlit8, load, issues);
    const jage::rhi::TextureHandle h_col16 = renderer.textures().texture("s1379/col16.png");
    std::printf("    surface 16-bit colour: issues %zu, format %d\n", issues.size(), h_col16.valid() ? static_cast<int>(sh.device->texture_desc(h_col16).format) : -1);
    JAGE_CHECK(issues.empty() && h_col16.valid() && sh.device->texture_desc(h_col16).format == jage::rhi::Format::RGBA8Srgb);
    std::vector<std::uint8_t> img_col16, img_col8;
    render_under_point_light(renderer, plane, m_col16, img_col16);
    render_under_point_light(renderer, plane, m_col8, img_col8);
    JAGE_CHECK(!img_col16.empty() && img_col16 == img_col8);

    // 2. 16-bit normal map: default compression rounds to 8-bit; compression: none keeps RGBA16Float precision
    auto render_normal = [&](const char* key, const char* tex, jage::assets::TextureCompression comp) -> float {
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        lit.surface.base_color = {0.8f, 0.8f, 0.8f, 1};
        lit.surface.smoothness = 0.0f;
        lit.surface.bump_scale = 8.0f;
        lit.textures["_BumpMap"] = tex;
        const rn::MaterialTextureImportLoader imp_loader = [comp](const std::string&, rn::MaterialTextureImport& out) {
            out.normal_map = true;
            out.role = jage::assets::TextureRole::Normal;
            out.compression = comp;
            return true;
        };
        const std::uint32_t m = rn::add_material_asset(renderer.materials(), renderer.textures(), key, lit, load, issues, {}, imp_loader);
        QuadScene qs;
        qs.make_camera({0, 4, 0}, rn::quat_from_euler_degrees(-90, 0, 0), {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, plane, m);
        const jage::ecs::TypeId ltypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity le = qs.world.create(ltypes);
        qs.world.get<jage::scene::Transform>(le)->position = {5.0f, 1.0f, 0.0f};
        rn::Light* pl = qs.world.get<rn::Light>(le);
        pl->kind = rn::LightKind::Point; pl->range = 20.0f; rn::set_reference_intensity(*pl, 80.0f);
        qs.world.advance_tick();
        std::vector<float> px;
        JAGE_CHECK(renderer.render_to_float(qs.world, small_settings(), px, error));
        return px.empty() ? 0.0f : px[(static_cast<std::size_t>(16) * 32 + 16) * 4];
    };
    images["s1379/nrm16a_bc.png"] = nrm16_a;
    images["s1379/nrm16b_bc.png"] = nrm16_b;
    const float n16a = render_normal("s1379-nrm16a", "s1379/nrm16a.png", jage::assets::TextureCompression::None);
    const float n16b = render_normal("s1379-nrm16b", "s1379/nrm16b.png", jage::assets::TextureCompression::None);
    const float n16_bc_a = render_normal("s1379-nrm16a-bc", "s1379/nrm16a_bc.png", jage::assets::TextureCompression::Normal);
    const float n16_bc_b = render_normal("s1379-nrm16b-bc", "s1379/nrm16b_bc.png", jage::assets::TextureCompression::Normal);
    const float n8a = render_normal("s1379-nrm8a", "s1379/nrm8a.png", jage::assets::TextureCompression::Normal);
    const float n8b = render_normal("s1379-nrm8b", "s1379/nrm8b.png", jage::assets::TextureCompression::Normal);
    const jage::rhi::TextureHandle h_nrm16 = renderer.textures().texture("s1379/nrm16a.png");
    const jage::rhi::TextureHandle h_nrm16_bc = renderer.textures().texture("s1379/nrm16a_bc.png");
    std::printf("    surface 16-bit normal: none=(%.6f, %.6f) diff=%.6f fmt=%d; default=(%.6f, %.6f) diff=%.6f fmt=%d; 8b=(%.6f, %.6f)\n",
                static_cast<double>(n16a), static_cast<double>(n16b), static_cast<double>(std::fabs(n16a - n16b)),
                h_nrm16.valid() ? static_cast<int>(sh.device->texture_desc(h_nrm16).format) : -1,
                static_cast<double>(n16_bc_a), static_cast<double>(n16_bc_b), static_cast<double>(std::fabs(n16_bc_a - n16_bc_b)),
                h_nrm16_bc.valid() ? static_cast<int>(sh.device->texture_desc(h_nrm16_bc).format) : -1,
                static_cast<double>(n8a), static_cast<double>(n8b));
    JAGE_CHECK(issues.empty() && h_nrm16.valid() && sh.device->texture_desc(h_nrm16).format == jage::rhi::Format::RG16Unorm);
    JAGE_CHECK(h_nrm16_bc.valid() && sh.device->texture_desc(h_nrm16_bc).format == jage::rhi::Format::RGBA8Unorm);
    JAGE_CHECK(std::fabs(n8a - n8b) < 1e-6f && std::fabs(n16_bc_a - n16_bc_b) < 1e-6f && std::fabs(n16a - n16b) > 1e-3f);

    // 3. 16-bit height map (_ParallaxMap): 4-channel keeps RGBA16Unorm, 1-channel keeps R16Unorm (read from .r)
    auto render_height = [&](const char* key, const char* tex) -> std::vector<float> {
        rn::MaterialAsset lit;
        lit.shader = "Lit";
        lit.surface.base_color = {1, 1, 1, 1};
        lit.surface.smoothness = 0.0f;
        lit.surface.parallax = 0.08f;
        lit.surface.parallax_bias = 0.0f;
        lit.textures["_BaseMap"] = "s1379/grad.png";
        lit.textures["_ParallaxMap"] = tex;
        const std::uint32_t m = rn::add_material_asset(renderer.materials(), renderer.textures(), key, lit, load, issues);
        QuadScene qs;
        qs.make_camera({0.0f, 1.0f, 2.5f}, rn::quat_from_euler_degrees(-22.0f, 0.0f, 0.0f), {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, plane, m);
        const jage::ecs::TypeId ltypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity le = qs.world.create(ltypes);
        qs.world.get<jage::scene::Transform>(le)->position = {0.0f, 4.0f, 0.0f};
        rn::Light* pl = qs.world.get<rn::Light>(le);
        pl->kind = rn::LightKind::Point; pl->range = 20.0f; rn::set_reference_intensity(*pl, 80.0f);
        qs.world.advance_tick();
        std::vector<float> px;
        JAGE_CHECK(renderer.render_to_float(qs.world, small_settings(), px, error));
        return px;
    };
    const std::vector<float> h16a = render_height("s1379-hgt16a", "s1379/hgt16a.png");
    const std::vector<float> h16b = render_height("s1379-hgt16b", "s1379/hgt16b.png");
    const std::vector<float> h16ga = render_height("s1379-hgt16ga", "s1379/hgt16gray_a.png");
    const std::vector<float> h16gb = render_height("s1379-hgt16gb", "s1379/hgt16gray_b.png");
    const std::vector<float> h8a = render_height("s1379-hgt8a", "s1379/hgt8a.png");
    const std::vector<float> h8b = render_height("s1379-hgt8b", "s1379/hgt8b.png");
    float hdiff16 = 0.0f, hdiff16g = 0.0f, hdiff8 = 0.0f;
    for (std::size_t i = 0; i < h16a.size() && i < h16b.size(); i += 4) hdiff16 = std::max(hdiff16, std::fabs(h16a[i] - h16b[i]));
    for (std::size_t i = 0; i < h16ga.size() && i < h16gb.size(); i += 4) hdiff16g = std::max(hdiff16g, std::fabs(h16ga[i] - h16gb[i]));
    for (std::size_t i = 0; i < h8a.size() && i < h8b.size(); i += 4) hdiff8 = std::max(hdiff8, std::fabs(h8a[i] - h8b[i]));
    const jage::rhi::TextureHandle h_hgt16 = renderer.textures().texture("s1379/hgt16a.png");
    const jage::rhi::TextureHandle h_hgt16g = renderer.textures().texture("s1379/hgt16gray_a.png");
    std::printf("    surface 16-bit height: max_diff rgba16=%.6f r16=%.6f 8b=%.6f; formats=%d,%d\n",
                static_cast<double>(hdiff16), static_cast<double>(hdiff16g), static_cast<double>(hdiff8),
                h_hgt16.valid() ? static_cast<int>(sh.device->texture_desc(h_hgt16).format) : -1,
                h_hgt16g.valid() ? static_cast<int>(sh.device->texture_desc(h_hgt16g).format) : -1);
    JAGE_CHECK(issues.empty() && h_hgt16.valid() && sh.device->texture_desc(h_hgt16).format == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(h_hgt16g.valid() && sh.device->texture_desc(h_hgt16g).format == jage::rhi::Format::R16Unorm);
    JAGE_CHECK(hdiff8 < 1e-6f && hdiff16 > 1e-4f && hdiff16g > 1e-4f);

    // 4. float file where display colour is expected fails with one issue naming property, file and format
    std::vector<std::string> refused;
    rn::MaterialAsset bad;
    bad.shader = "Lit";
    bad.textures["_BaseMap"] = "s1379/hdr.exr";
    (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-hdr", bad, load, refused);
    std::printf("    surface float colour: %s\n", refused.empty() ? "no issue" : refused[0].c_str());
    JAGE_CHECK(refused.size() == 1 && refused[0].find("_BaseMap") != std::string::npos && refused[0].find("s1379/hdr.exr") != std::string::npos && refused[0].find("32-bit float") != std::string::npos);
}

// Terrain loader: 16-bit splat as 8-bit twin, 16-bit normal/mask keep precision, float splat gives one issue
JAGE_TEST(urpshadersgpu, terrain_material_loads_16bit_splat_and_data_layers_and_refuses_float_splat) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    const jage::assets::Image splat16 = make_solid_u16_png(4, 24000, 48000, 12000, 65535);
    const jage::assets::Image splat8 = to_eight_twin(splat16);
    const jage::assets::Image nrm8 = solid_image(4, 0.5f, 0.5f, 1.0f, 1.0f);
    const jage::assets::Image mask8 = solid_image(4, 0.5f, 0.5f, 0.5f, 0.5f);
    const jage::assets::Image nrm16 = make_solid_u16_png(4, 32900, 32768, 65535, 65535);
    const jage::assets::Image mask16 = make_solid_u16_png(4, 16384, 32768, 49152, 65535);
    const jage::assets::Image hdr = make_solid_f32_exr(4, 0.5f, 0.5f, 0.5f, 1.0f);
    std::map<std::string, jage::assets::Image> images{
        {"s1379/splat16.png", splat16}, {"s1379/splat8.png", splat8},
        {"s1379/tnrm8.png", nrm8}, {"s1379/tmask8.png", mask8},
        {"s1379/tnrm16.png", nrm16}, {"s1379/tmask16.png", mask16}, {"s1379/tsplat_hdr.exr", hdr}};
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& out) {
        const auto it = images.find(ref);
        if (it == images.end()) return false;
        out = it->second;
        return true;
    };
    const std::uint32_t plane = renderer.meshes().add_primitive("s1379-ter-plane", rn::make_plane(6, 1));
    std::vector<std::string> issues;
    rn::MaterialAsset t16, t8;
    t16.shader = t8.shader = "TerrainLit";
    t16.terrain.layers.resize(2); t8.terrain.layers.resize(2);
    t16.textures["_Splat0"] = "s1379/splat16.png";
    t16.textures["_Splat1"] = "s1379/splat8.png";
    t16.textures["_Normal0"] = "s1379/tnrm8.png";
    t16.textures["_Normal1"] = "s1379/tnrm16.png";
    t16.textures["_Mask0"] = "s1379/tmask8.png";
    t16.textures["_Mask1"] = "s1379/tmask16.png";
    t8.textures["_Splat0"] = "s1379/splat8.png";
    t8.textures["_Splat1"] = "s1379/splat8.png";
    t8.textures["_Normal0"] = "s1379/tnrm8.png";
    t8.textures["_Normal1"] = "s1379/tnrm16.png";
    t8.textures["_Mask0"] = "s1379/tmask8.png";
    t8.textures["_Mask1"] = "s1379/tmask16.png";
    std::vector<std::string> infos;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Info && d.subsystem == "renderer")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };
    const rn::MaterialTextureImportLoader imp_ter = [](const std::string& ref, rn::MaterialTextureImport& out) {
        if (ref == "s1379/tnrm16.png" || ref == "s1379/tmask16.png") { out.compression = jage::assets::TextureCompression::None; return true; }
        return false;
    };
    jage::core::set_diagnostic_listener(on_diag, &infos, nullptr);
    const std::uint32_t m16 = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-ter16", t16, load, issues, {}, imp_ter);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    const std::uint32_t m8 = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-ter8", t8, load, issues, {}, imp_ter);
    const jage::rhi::TextureHandle h_splat = renderer.textures().texture("s1379-ter16#splat");
    const jage::rhi::TextureHandle h_nrm = renderer.textures().texture("s1379-ter16#normal");
    const jage::rhi::TextureHandle h_mask = renderer.textures().texture("s1379-ter16#mask");
    std::size_t nrm_info = 0, mask_info = 0;
    for (const std::string& msg : infos) {
        if (msg.find("s1379-ter16#normal") != std::string::npos && msg.find("rg16-unorm") != std::string::npos && msg.find("_Normal1") != std::string::npos && msg.find("s1379/tnrm16.png") != std::string::npos) ++nrm_info;
        if (msg.find("s1379-ter16#mask") != std::string::npos && msg.find("rgba16-unorm") != std::string::npos && msg.find("_Mask1") != std::string::npos && msg.find("s1379/tmask16.png") != std::string::npos) ++mask_info;
    }
    std::printf("    terrain 16-bit: issues %zu, splat %d, normal %d, mask %d, promo infos normal=%zu mask=%zu\n", issues.size(),
                h_splat.valid() ? static_cast<int>(sh.device->texture_desc(h_splat).format) : -1,
                h_nrm.valid() ? static_cast<int>(sh.device->texture_desc(h_nrm).format) : -1,
                h_mask.valid() ? static_cast<int>(sh.device->texture_desc(h_mask).format) : -1,
                nrm_info, mask_info);
    JAGE_CHECK(issues.empty() && h_splat.valid() && sh.device->texture_desc(h_splat).format == jage::rhi::Format::RGBA8Srgb);
    JAGE_CHECK(h_nrm.valid() && sh.device->texture_desc(h_nrm).format == jage::rhi::Format::RG16Unorm && nrm_info == 1);
    JAGE_CHECK(h_mask.valid() && sh.device->texture_desc(h_mask).format == jage::rhi::Format::RGBA16Unorm && mask_info == 1);
    std::vector<std::uint8_t> img16, img8;
    render_under_point_light(renderer, plane, m16, img16);
    render_under_point_light(renderer, plane, m8, img8);
    JAGE_CHECK(!img16.empty() && img16 == img8);

    std::vector<std::string> refused;
    rn::MaterialAsset bad;
    bad.shader = "TerrainLit";
    bad.terrain.layers.resize(1);
    bad.textures["_Splat0"] = "s1379/tsplat_hdr.exr";
    (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "s1379-ter-hdr", bad, load, refused);
    std::printf("    terrain float splat: %s\n", refused.empty() ? "no issue" : refused[0].c_str());
    JAGE_CHECK(refused.size() == 1 && refused[0].find("_Splat0") != std::string::npos && refused[0].find("s1379/tsplat_hdr.exr") != std::string::npos && refused[0].find("32-bit float") != std::string::npos);
}

// 16-bit data inputs whose shaders read .g/.a (occlusion, metallic-gloss, detail mask, clear coat) and mixed RGBA8/16-bit arrays keep all channels.
JAGE_TEST(urpshadersgpu, sixteen_bit_material_inputs_keep_every_sampled_channel_and_mixed_arrays) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;

    // 16-bit grayscale occlusion map (channels == 1, gray value 52000/65535 ~= 0.793 in RGB)
    jage::assets::Image occ_gray = make_solid_u16_png(4, 52000, 52000, 52000, 65535);
    occ_gray.channels = 1; occ_gray.srgb = false;
    // 16-bit RGBA metallic-smoothness map (metallic .r = 0.5, smoothness .a = 0.25)
    jage::assets::Image met_rgba = make_solid_u16_png(4, 32768, 0, 0, 16384);
    met_rgba.srgb = false;
    // 16-bit detail mask with distinct .a = 0.25 and bright green detail albedo to expose .a loss
    jage::assets::Image det_mask = make_solid_u16_png(4, 65535, 65535, 65535, 16384);
    det_mask.srgb = false;
    const jage::assets::Image det_albedo = solid_image(4, 0.1f, 0.9f, 0.1f, 1.0f);
    // 16-bit clear-coat map with coat mask .r = 1.0 and coat smoothness .g = 0.2
    jage::assets::Image coat_map = make_solid_u16_png(4, 65535, 13107, 0, 65535);
    coat_map.srgb = false;

    std::map<std::string, jage::assets::Image> images{
        {"s1423/occ_gray.png", occ_gray},
        {"s1423/occ_gray_height_role.png", occ_gray},
        {"s1423/met_rgba.png", met_rgba},
        {"s1423/det_mask.png", det_mask},
        {"s1423/det_albedo.png", det_albedo},
        {"s1423/coat_map.png", coat_map}};
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& out) {
        const auto it = images.find(ref);
        if (it == images.end()) return false;
        out = it->second;
        return true;
    };
    const rn::MaterialTextureImportLoader imp_loader = [](const std::string& ref, rn::MaterialTextureImport& out) {
        out.compression = jage::assets::TextureCompression::None;
        out.srgb = 0;
        if (ref == "s1423/occ_gray.png") out.role = jage::assets::TextureRole::Data;
        else if (ref == "s1423/occ_gray_height_role.png") out.role = jage::assets::TextureRole::Height;
        else if (ref == "s1423/met_rgba.png") out.role = jage::assets::TextureRole::Metallic;
        else if (ref == "s1423/det_mask.png" || ref == "s1423/coat_map.png") out.role = jage::assets::TextureRole::Mask;
        else if (ref == "s1423/det_albedo.png") { out.srgb = 1; out.role = jage::assets::TextureRole::Color; }
        return true;
    };

    // Upload RGBA16Float reference twins directly so we compare rendered pixels against the pre-unorm16 format
    JAGE_CHECK(renderer.textures().add_image("s1423/ref_occ_f16", occ_gray, true) != 0);
    JAGE_CHECK(renderer.textures().add_image("s1423/ref_met_f16", met_rgba, true) != 0);
    JAGE_CHECK(renderer.textures().add_image("s1423/ref_det_f16", det_mask, true) != 0);
    JAGE_CHECK(renderer.textures().add_image("s1423/ref_coat_f16", coat_map, true) != 0);

    const std::uint32_t plane = renderer.meshes().add_primitive("s1423-plane", rn::make_plane(6, 1));
    auto render_lit = [&](std::uint32_t mat, bool with_ambient) -> std::array<float, 3> {
        QuadScene qs;
        qs.make_camera({0, 3.0f, 2.0f}, rn::quat_from_euler_degrees(-56, 0, 0), {0, 0, 0, 1});
        (void)qs.add(renderer, {0, 0, 0}, plane, mat);
        const jage::ecs::TypeId ltypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity le = qs.world.create(ltypes);
        qs.world.get<jage::scene::Transform>(le)->position = {0.0f, 3.0f, -2.0f};
        rn::Light* pl = qs.world.get<rn::Light>(le);
        pl->kind = rn::LightKind::Point; pl->range = 20.0f; rn::set_reference_intensity(*pl, 80.0f);
        if (with_ambient) {
            const jage::ecs::TypeId etypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
            const jage::ecs::Entity ee = qs.world.create(etypes);
            rn::Environment* env = qs.world.get<rn::Environment>(ee);
            env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0.8f, 0.8f, 0.8f, 1}; env->reflection_intensity = 0;
        }
        qs.world.advance_tick();
        const rn::RenderSettings rs = small_settings();
        std::vector<float> px;
        JAGE_CHECK(renderer.render_to_float(qs.world, rs, px, error));
        const std::size_t c = (static_cast<std::size_t>(16) * 32 + 16) * 4;
        return px.size() >= c + 3 ? std::array<float, 3>{px[c], px[c + 1], px[c + 2]} : std::array<float, 3>{0, 0, 0};
    };
    auto max_rgb_diff = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return std::max({std::fabs(a[0] - b[0]), std::fabs(a[1] - b[1]), std::fabs(a[2] - b[2])});
    };

    std::vector<std::string> issues;
    // 1. 16-bit gray _OcclusionMap (.g sampled): stays RGBA16Unorm and matches RGBA16Float (never darkens to 0)
    rn::MaterialAsset occ_m, occ_h_m, occ_ref;
    occ_m.shader = occ_h_m.shader = occ_ref.shader = "Lit";
    occ_m.surface.base_color = occ_h_m.surface.base_color = occ_ref.surface.base_color = {0.8f, 0.8f, 0.8f, 1};
    occ_m.surface.smoothness = occ_h_m.surface.smoothness = occ_ref.surface.smoothness = 0.0f;
    occ_m.surface.occlusion_strength = occ_h_m.surface.occlusion_strength = occ_ref.surface.occlusion_strength = 1.0f;
    occ_m.textures["_OcclusionMap"] = "s1423/occ_gray.png";
    occ_h_m.textures["_OcclusionMap"] = "s1423/occ_gray_height_role.png";
    occ_ref.textures["_OcclusionMap"] = "s1423/ref_occ_f16";
    const std::uint32_t m_occ = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ", occ_m, load, issues, {}, imp_loader);
    const std::uint32_t m_occ_h = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ-h", occ_h_m, load, issues, {}, imp_loader);
    const std::uint32_t m_occ_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ-ref", occ_ref, load, issues, {}, imp_loader);
    const auto p_occ = render_lit(m_occ, true), p_occ_h = render_lit(m_occ_h, true), p_occ_ref = render_lit(m_occ_ref, true);
    const float occ_diff = max_rgb_diff(p_occ, p_occ_ref), occ_h_diff = max_rgb_diff(p_occ_h, p_occ_ref);
    std::printf("    16-bit gray occlusion: fmt=%d/%d got=(%.4f,%.4f) ref=%.4f diff=%.5f/%.5f\n",
                static_cast<int>(renderer.textures().format("s1423/occ_gray.png")),
                static_cast<int>(renderer.textures().format("s1423/occ_gray_height_role.png")),
                static_cast<double>(p_occ[0]), static_cast<double>(p_occ_h[0]), static_cast<double>(p_occ_ref[0]),
                static_cast<double>(occ_diff), static_cast<double>(occ_h_diff));
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(renderer.textures().format("s1423/occ_gray.png") == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(renderer.textures().format("s1423/occ_gray_height_role.png") == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(occ_diff < 2e-3f && occ_h_diff < 2e-3f);

    // 2. 16-bit RGBA _MetallicGlossMap (.r metallic + .a smoothness): stays RGBA16Unorm and matches RGBA16Float
    rn::MaterialAsset met_m, met_ref;
    met_m.shader = met_ref.shader = "Lit";
    met_m.surface.base_color = met_ref.surface.base_color = {0.8f, 0.8f, 0.8f, 1};
    met_m.surface.metallic = met_ref.surface.metallic = 1.0f;
    met_m.surface.smoothness = met_ref.surface.smoothness = 1.0f;
    met_m.textures["_MetallicGlossMap"] = "s1423/met_rgba.png";
    met_ref.textures["_MetallicGlossMap"] = "s1423/ref_met_f16";
    const std::uint32_t m_met = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-met", met_m, load, issues, {}, imp_loader);
    const std::uint32_t m_met_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-met-ref", met_ref, load, issues, {}, imp_loader);
    const auto p_met = render_lit(m_met, false), p_met_ref = render_lit(m_met_ref, false);
    const float met_diff = max_rgb_diff(p_met, p_met_ref);
    std::printf("    16-bit rgba metallic-gloss: fmt=%d got=%.4f ref=%.4f diff=%.5f\n",
                static_cast<int>(renderer.textures().format("s1423/met_rgba.png")),
                static_cast<double>(p_met[0]), static_cast<double>(p_met_ref[0]), static_cast<double>(met_diff));
    JAGE_CHECK(renderer.textures().format("s1423/met_rgba.png") == jage::rhi::Format::RGBA16Unorm);
    JAGE_CHECK(met_diff < 2e-3f);

    // 3. 16-bit _DetailMask (.a) and _ClearCoatMap (.r, .g): stay RGBA16Unorm and match RGBA16Float
    rn::MaterialAsset det_m, det_ref;
    det_m.shader = det_ref.shader = "Lit";
    det_m.surface.base_color = det_ref.surface.base_color = {0.8f, 0.8f, 0.8f, 1};
    det_m.surface.smoothness = det_ref.surface.smoothness = 0.0f;
    det_m.surface.detail_albedo_scale = det_ref.surface.detail_albedo_scale = 2.0f;
    det_m.textures["_DetailAlbedoMap"] = det_ref.textures["_DetailAlbedoMap"] = "s1423/det_albedo.png";
    det_m.textures["_DetailMask"] = "s1423/det_mask.png";
    det_ref.textures["_DetailMask"] = "s1423/ref_det_f16";
    const std::uint32_t m_det = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-det", det_m, load, issues, {}, imp_loader);
    const std::uint32_t m_det_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-det-ref", det_ref, load, issues, {}, imp_loader);
    const float det_diff = max_rgb_diff(render_lit(m_det, false), render_lit(m_det_ref, false));
    std::printf("    16-bit detail mask: fmt=%d diff=%.5f\n", static_cast<int>(renderer.textures().format("s1423/det_mask.png")), static_cast<double>(det_diff));
    JAGE_CHECK(renderer.textures().format("s1423/det_mask.png") == jage::rhi::Format::RGBA16Unorm && det_diff < 2e-3f);

    rn::MaterialAsset coat_m, coat_ref;
    coat_m.shader = coat_ref.shader = "ComplexLit";
    coat_m.surface.base_color = coat_ref.surface.base_color = {0.5f, 0.5f, 0.5f, 1};
    coat_m.surface.clear_coat = coat_ref.surface.clear_coat = true;
    coat_m.surface.clear_coat_mask = coat_ref.surface.clear_coat_mask = 1.0f;
    coat_m.surface.clear_coat_smoothness = coat_ref.surface.clear_coat_smoothness = 1.0f;
    coat_m.textures["_ClearCoatMap"] = "s1423/coat_map.png";
    coat_ref.textures["_ClearCoatMap"] = "s1423/ref_coat_f16";
    const std::uint32_t m_coat = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-coat", coat_m, load, issues, {}, imp_loader);
    const std::uint32_t m_coat_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-coat-ref", coat_ref, load, issues, {}, imp_loader);
    const auto p_coat = render_lit(m_coat, false), p_coat_ref = render_lit(m_coat_ref, false);
    const float coat_diff = max_rgb_diff(p_coat, p_coat_ref);
    std::printf("    16-bit clear-coat: fmt=%d got=%.4f ref=%.4f diff=%.5f\n",
                static_cast<int>(renderer.textures().format("s1423/coat_map.png")),
                static_cast<double>(p_coat[0]), static_cast<double>(p_coat_ref[0]), static_cast<double>(coat_diff));
    JAGE_CHECK(renderer.textures().format("s1423/coat_map.png") == jage::rhi::Format::RGBA16Unorm && coat_diff < 2e-3f);

    // 4. Mixed add_array (RGBA8 layer with distinct G/B/A + 1-channel 16-bit layer) keeps RGBA16Unorm and all 4 channels
    jage::assets::Image rgba8_layer = solid_image(4, 0.25f, 0.75f, 0.5f, 0.8f);
    rgba8_layer.srgb = false;
    jage::assets::Image gray16_layer = make_solid_u16_png(4, 40000, 40000, 40000, 65535);
    gray16_layer.channels = 1;
    const jage::assets::Image mixed_layers[2] = {rgba8_layer, gray16_layer};
    const std::uint32_t mixed_idx = renderer.textures().add_array("s1423/mixed_array", mixed_layers, false);
    const jage::rhi::Format mixed_fmt = renderer.textures().format("s1423/mixed_array");
    std::printf("    mixed rgba8 + 1ch-rgba16 array: idx=%u fmt=%d\n", mixed_idx, static_cast<int>(mixed_fmt));
    JAGE_CHECK(mixed_idx != 0 && mixed_fmt == jage::rhi::Format::RGBA16Unorm);
    // TerrainLit with layer 0 RGBA8 mask + layer 1 16-bit gray mask: layer 0's .g occlusion and .a smoothness stay intact
    images["s1423/ter_splat.png"] = solid_image(4, 0.8f, 0.8f, 0.8f, 1.0f);
    images["s1423/ter_mask8.png"] = rgba8_layer;
    images["s1423/ter_mask16g.png"] = gray16_layer;
    jage::assets::Image gray16_4ch = gray16_layer;
    gray16_4ch.channels = 4;
    images["s1423/ter_mask16_4ch.png"] = gray16_4ch;
    rn::MaterialAsset ter_mix, ter_ref;
    ter_mix.shader = ter_ref.shader = "TerrainLit";
    ter_mix.terrain.layers.resize(2); ter_ref.terrain.layers.resize(2);
    ter_mix.textures["_Splat0"] = ter_ref.textures["_Splat0"] = "s1423/ter_splat.png";
    ter_mix.textures["_Splat1"] = ter_ref.textures["_Splat1"] = "s1423/ter_splat.png";
    ter_mix.textures["_Mask0"] = ter_ref.textures["_Mask0"] = "s1423/ter_mask8.png";
    ter_mix.textures["_Mask1"] = "s1423/ter_mask16g.png";
    ter_ref.textures["_Mask1"] = "s1423/ter_mask16_4ch.png";
    const rn::MaterialTextureImportLoader ter_imp = [](const std::string& ref, rn::MaterialTextureImport& out) {
        if (ref == "s1423/ter_mask16g.png" || ref == "s1423/ter_mask16_4ch.png") { out.compression = jage::assets::TextureCompression::None; out.srgb = 0; return true; }
        return false;
    };
    const std::uint32_t m_ter_mix = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-ter-mix", ter_mix, load, issues, {}, ter_imp);
    const std::uint32_t m_ter_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-ter-ref", ter_ref, load, issues, {}, ter_imp);
    const auto p_ter_mix = render_lit(m_ter_mix, true), p_ter_ref = render_lit(m_ter_ref, true);
    const float ter_diff = max_rgb_diff(p_ter_mix, p_ter_ref);
    std::printf("    mixed terrain mask array: fmt=%d got=%.4f ref=%.4f diff=%.5f\n",
                static_cast<int>(renderer.textures().format("s1423-ter-mix#mask")),
                static_cast<double>(p_ter_mix[0]), static_cast<double>(p_ter_ref[0]), static_cast<double>(ter_diff));
    JAGE_CHECK(renderer.textures().format("s1423-ter-mix#mask") == jage::rhi::Format::RGBA16Unorm && ter_diff < 2e-3f);

    // 5. SHOULD: _TerrainHolesTexture takes R16Unorm and _DetailNormalMap takes RG16Unorm
    jage::assets::Image holes16 = make_solid_u16_png(4, 50000, 50000, 50000, 65535);
    holes16.channels = 1; holes16.srgb = false;
    jage::assets::Image dnrm16 = make_solid_u16_png(4, 32900, 32768, 65535, 65535);
    dnrm16.srgb = false;
    images["s1423/holes16.png"] = holes16;
    images["s1423/dnrm16.png"] = dnrm16;
    rn::MaterialAsset ter_holes;
    ter_holes.shader = "TerrainLit";
    ter_holes.terrain.layers.resize(1);
    ter_holes.textures["_Splat0"] = "s1423/ter_splat.png";
    ter_holes.textures["_TerrainHolesTexture"] = "s1423/holes16.png";
    const rn::MaterialTextureImportLoader holes_imp = [](const std::string& ref, rn::MaterialTextureImport& out) {
        if (ref == "s1423/holes16.png" || ref == "s1423/dnrm16.png") { out.compression = jage::assets::TextureCompression::None; out.srgb = 0; return true; }
        return false;
    };
    (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-ter-holes", ter_holes, load, issues, {}, holes_imp);
    rn::MaterialAsset dnrm_m;
    dnrm_m.shader = "Lit";
    dnrm_m.textures["_DetailNormalMap"] = "s1423/dnrm16.png";
    (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-dnrm", dnrm_m, load, issues, {}, holes_imp);
    std::printf("    holes fmt=%d detail_normal fmt=%d\n",
                static_cast<int>(renderer.textures().format("s1423/holes16.png")),
                static_cast<int>(renderer.textures().format("s1423/dnrm16.png")));
    JAGE_CHECK(renderer.textures().format("s1423/holes16.png") == jage::rhi::Format::R16Unorm);
    JAGE_CHECK(renderer.textures().format("s1423/dnrm16.png") == jage::rhi::Format::RG16Unorm);

    // 6. MUST: one 16-bit gray file bound as _ParallaxMap and _OcclusionMap in both orders matches RGBA16Float
    jage::assets::Image shared_gray = make_solid_u16_png(4, 52000, 52000, 52000, 65535);
    shared_gray.channels = 1; shared_gray.srgb = false;
    jage::assets::Image grad;
    grad.width = 2; grad.height = 2; grad.format = jage::assets::PixelFormat::RGBA8; grad.srgb = false;
    grad.pixels = {0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    images["s1423/shared_a.png"] = shared_gray;
    images["s1423/shared_b.png"] = shared_gray;
    images["s1423/grad.png"] = grad;
    JAGE_CHECK(renderer.textures().add_image("s1423/ref_shared_f16", shared_gray, true) != 0);
    const rn::MaterialTextureImportLoader shared_imp = [](const std::string& ref, rn::MaterialTextureImport& out) {
        if (ref == "s1423/shared_a.png" || ref == "s1423/shared_b.png") { out.compression = jage::assets::TextureCompression::None; out.srgb = 0; out.role = jage::assets::TextureRole::Data; return true; }
        return false;
    };
    auto make_par = [](const char* tex) {
        rn::MaterialAsset m;
        m.shader = "Lit";
        m.surface.base_color = {1, 1, 1, 1};
        m.surface.smoothness = 0.0f;
        m.surface.parallax = 0.08f;
        m.surface.parallax_bias = 0.0f;
        m.textures["_BaseMap"] = "s1423/grad.png";
        m.textures["_ParallaxMap"] = tex;
        return m;
    };
    auto make_occ = [](const char* tex) {
        rn::MaterialAsset m;
        m.shader = "Lit";
        m.surface.base_color = {0.8f, 0.8f, 0.8f, 1};
        m.surface.smoothness = 0.0f;
        m.surface.occlusion_strength = 1.0f;
        m.textures["_OcclusionMap"] = tex;
        return m;
    };
    // Order A: parallax first (R16Unorm), then occlusion on the same file (must not reuse R16Unorm), then second occlusion (reuses 4-ch entry)
    const std::uint32_t m_par_a = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-par-a", make_par("s1423/shared_a.png"), load, issues, {}, shared_imp);
    const std::size_t count_after_par_a = renderer.textures().count();
    const std::uint32_t m_occ_a = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ-a", make_occ("s1423/shared_a.png"), load, issues, {}, shared_imp);
    const std::size_t count_after_occ_a = renderer.textures().count();
    (void)rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ-a2", make_occ("s1423/shared_a.png"), load, issues, {}, shared_imp);
    const std::size_t count_after_occ_a2 = renderer.textures().count();
    // Order B: occlusion first (RGBA16Unorm), then parallax on the same file (reuses RGBA16Unorm, reads .g)
    const std::uint32_t m_occ_b = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-occ-b", make_occ("s1423/shared_b.png"), load, issues, {}, shared_imp);
    const std::size_t count_after_occ_b = renderer.textures().count();
    const std::uint32_t m_par_b = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-par-b", make_par("s1423/shared_b.png"), load, issues, {}, shared_imp);
    const std::size_t count_after_par_b = renderer.textures().count();
    const std::uint32_t m_par_ref = rn::add_material_asset(renderer.materials(), renderer.textures(), "s1423-par-ref", make_par("s1423/ref_shared_f16"), load, issues, {}, shared_imp);

    const auto p_occ_a = render_lit(m_occ_a, true), p_occ_b = render_lit(m_occ_b, true);
    const float occ_a_diff = max_rgb_diff(p_occ_a, p_occ_ref), occ_b_diff = max_rgb_diff(p_occ_b, p_occ_ref);
    const auto p_par_a = render_lit(m_par_a, false), p_par_b = render_lit(m_par_b, false), p_par_ref = render_lit(m_par_ref, false);
    const float par_a_diff = max_rgb_diff(p_par_a, p_par_ref), par_b_diff = max_rgb_diff(p_par_b, p_par_ref);
    std::printf("    shared file order A (par->occ): occ=%.4f ref=%.4f diff=%.5f par_diff=%.5f counts=%zu->%zu->%zu\n",
                static_cast<double>(p_occ_a[0]), static_cast<double>(p_occ_ref[0]), static_cast<double>(occ_a_diff), static_cast<double>(par_a_diff),
                count_after_par_a, count_after_occ_a, count_after_occ_a2);
    std::printf("    shared file order B (occ->par): occ=%.4f ref=%.4f diff=%.5f par_diff=%.5f counts=%zu->%zu\n",
                static_cast<double>(p_occ_b[0]), static_cast<double>(p_occ_ref[0]), static_cast<double>(occ_b_diff), static_cast<double>(par_b_diff),
                count_after_occ_b, count_after_par_b);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(occ_a_diff < 2e-3f && occ_b_diff < 2e-3f && par_a_diff < 2e-3f && par_b_diff < 2e-3f);
    JAGE_CHECK(count_after_occ_a == count_after_par_a + 1 && count_after_occ_a2 == count_after_occ_a);
    JAGE_CHECK(count_after_par_b == count_after_occ_b);
}

// Material render_queue and stencil fields: JSON round-trip, pack/unpack, URP conversion, RuntimeMaterial, and CLI `jage material set`.
JAGE_TEST(urpshaders, material_render_queue_stencil_round_trip_conversion_and_cli) {
    rn::MaterialAsset a;
    a.name = "ship-hull";
    a.shader = "Lit";
    a.queue = 2990;
    a.surface.stencil_compare = rn::StencilCompare::Always;
    a.surface.stencil_ref = 8;
    a.surface.stencil_read_mask = 0x0F;
    a.surface.stencil_write_mask = 0xFF;
    a.surface.stencil_pass = rn::StencilOp::Replace;
    a.surface.stencil_fail = rn::StencilOp::Keep;
    a.surface.stencil_depth_fail = rn::StencilOp::IncClamp;
    const json::Value j = a.to_json();
    JAGE_CHECK(j.find("render_queue") != nullptr && j.find("render_queue")->as_int() == 2990);
    rn::MaterialAsset b;
    std::string err;
    JAGE_CHECK(b.from_json(j, err) && b.queue == 2990);
    JAGE_CHECK(b.surface.stencil_compare == rn::StencilCompare::Always && b.surface.stencil_ref == 8);
    JAGE_CHECK(b.surface.stencil_read_mask == 0x0F && b.surface.stencil_write_mask == 0xFF);
    JAGE_CHECK(b.surface.stencil_pass == rn::StencilOp::Replace && b.surface.stencil_depth_fail == rn::StencilOp::IncClamp);
    // Default queue is omitted from canonical JSON.
    rn::MaterialAsset def;
    def.shader = "Lit";
    JAGE_CHECK(def.to_json().find("render_queue") == nullptr);
    // Pack/unpack and no-op suppression (Always + Keep packs to 0).
    const std::uint32_t packed = rn::pack_stencil_state(b.stencil());
    JAGE_CHECK(packed != 0);
    const jage::rhi::StencilState unp = rn::unpack_stencil_state(packed);
    JAGE_CHECK(unp.enabled && unp.compare == jage::rhi::CompareOp::Always && unp.pass == jage::rhi::StencilOp::Replace && unp.depth_fail == jage::rhi::StencilOp::IncClamp && unp.read_mask == 0x0F && unp.write_mask == 0xFF);
    rn::MaterialStencil noop;
    noop.compare = rn::StencilCompare::Always;
    JAGE_CHECK(rn::pack_stencil_state(noop) == 0);
    JAGE_CHECK(rn::material_is_after_depth_copy(false, 2501) && !rn::material_is_after_depth_copy(false, 2500) && !rn::material_is_after_depth_copy(true, 2990));

    // JAGE/Water's transparency uses the single queue cutoff rule in both transparent() and record().
    {
        rn::MaterialAsset er;
        er.shader = std::string(rn::kJageWater);
        er.water.render_queue = 3000;
        JAGE_CHECK(er.transparent() && (er.record().flags & rn::kTransparent) != 0);
        er.queue = 2400;
        JAGE_CHECK(!er.transparent() && (er.record().flags & rn::kTransparent) == 0);
        er.queue = 2990;
        JAGE_CHECK(er.transparent() && (er.record().flags & rn::kTransparent) != 0);
    }

    // RuntimeMaterial sets _Stencil* aliases, stencil_* names and render queue.
    rn::RuntimeMaterial rm("Lit");
    rm.set_render_queue(2990);
    JAGE_CHECK(rm.set_float("_StencilRef", 8) && rm.set_float("_StencilComp", 8) && rm.set_float("_StencilPass", 2) && rm.set_float("_StencilWriteMask", 255));
    float got_ref = 0;
    JAGE_CHECK(rm.get_float("stencil_ref", got_ref) && got_ref == 8.0f);
    rm.set_temporal_response(rn::TemporalResponse::Reactive);
    rm.set_reactive_scale(1.5f);
    JAGE_CHECK(rm.reactive_scale() == 1.0f && rm.set_float("reactive_scale", 0.5f) && !rm.set_float("temporal_response", 7.0f));
    {
        const rn::GpuMaterial stated = rm.resolved().record();
        float response = 0;
        JAGE_CHECK(rn::temporal_response(stated) == rn::TemporalResponse::Reactive && std::fabs(rn::reactive_scale(stated) - 0.5f) < 0.003f && rm.get_float("temporal_response", response) && response == 2.0f);
    }
    // Six-way runtime properties belong to particle materials alone and never alias Lit's detail scales.
    JAGE_CHECK(rm.set_float("_DetailAlbedoMapScale", 1.5f) && !rm.set_float("_SixWayAbsorption", 0.4f) && !rm.set_float("_SixWayAmbient", 2.0f));
    float detail_scale = 0.0f;
    JAGE_CHECK(rm.get_float("_DetailAlbedoMapScale", detail_scale) && std::fabs(detail_scale - 1.5f) < 1e-4f);
    rn::RuntimeMaterial prm("ParticlesLit");
    float sw_abs = 0.0f, sw_amb = 0.0f;
    JAGE_CHECK(prm.set_float("_SixWayAbsorption", 0.4f) && prm.set_float("_SixWayAmbient", 1.75f));
    JAGE_CHECK(prm.get_float("_SixWayAbsorption", sw_abs) && std::fabs(sw_abs - 0.4f) < 1e-4f && prm.get_float("_SixWayAmbient", sw_amb) && std::fabs(sw_amb - 1.75f) < 1e-4f);
    const rn::MaterialAsset resolved = rm.resolved();
    JAGE_CHECK(resolved.queue == 2990 && resolved.surface.stencil_ref == 8 && resolved.surface.stencil_compare == rn::StencilCompare::Always && resolved.surface.stencil_pass == rn::StencilOp::Replace);

    // CLI twin `jage material set` updates render_queue and stencil fields on disk, and refuses bad values or non-Surface stencil flags.
    const jage::test::TempDir tmp("material-stencil-cli");
    const std::string file = p::join(tmp.path(), "hull.material.json");
    JAGE_CHECK(p::write_text(file, json::write(def.to_json()) + "\n"));
    p::ProcessResult res;
    const std::string_view argv[] = {"material", "set", file, "--render-queue", "2990", "--stencil-compare", "always", "--stencil-ref", "8", "--stencil-pass", "replace"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, argv, res, 0));
    std::string text;
    json::Value parsed;
    json::ParseError perr;
    rn::MaterialAsset after;
    JAGE_CHECK(p::read_text(file, text) && json::parse(text, parsed, perr) && after.from_json(parsed, err));
    JAGE_CHECK(after.queue == 2990 && after.surface.stencil_compare == rn::StencilCompare::Always && after.surface.stencil_ref == 8 && after.surface.stencil_pass == rn::StencilOp::Replace);
    const std::string_view bad_ref[] = {"material", "set", file, "--stencil-ref", "999"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_ref, res, 2));
    const std::string_view bad_q[] = {"material", "set", file, "--render-queue", "abc"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_q, res, 2));
    rn::MaterialAsset particle_mat;
    particle_mat.shader = "ParticlesLit";
    const std::string pfile = p::join(tmp.path(), "spark.material.json");
    JAGE_CHECK(p::write_text(pfile, json::write(particle_mat.to_json()) + "\n"));
    const std::string_view non_surface[] = {"material", "set", pfile, "--stencil-ref", "8"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, non_surface, res, 1));
}

// Stencil and after-depth-copy queue scene at 1x and 4x MSAA: queue-2000 shallowed vs queue-2990 refracted + stencil-marked.
JAGE_TEST(urpshadersgpu, stencil_queue_scene_keeps_late_opaque_out_of_depth_copy_and_marks_stencil) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "stencil queue scene")) return;
    if (!sh.device->supports_format(jage::rhi::Format::D32FloatS8, jage::rhi::TextureUsage::DepthStencil)) { std::printf("    device lacks D32FloatS8: skipped\n"); return; }
    const jage::rhi::Backend backend = sh.device->capabilities().backend;
    for (const std::uint32_t msaa : {1u, 4u}) {
        rn::Renderer renderer(*sh.device);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::StencilQueueScene sq;
        JAGE_CHECK(rn::build_stencil_queue_scene(renderer, world, sq, error));
        if (rn::Camera* cam = world.get<rn::Camera>(sq.camera)) cam->msaa = msaa;
        const rn::RenderSettings settings = rn::stencil_queue_scene_settings(msaa);
        std::vector<std::uint8_t> first, second, ref;
        JAGE_CHECK(renderer.render_to_image(world, settings, first, error));
        JAGE_CHECK(renderer.render_to_image(world, settings, second, error));
        JAGE_CHECK(first == second);

        // Project left cube top, right cube top and mid-water centre to inspect pixels directly.
        const rn::Camera& c = *world.get_read<rn::Camera>(sq.camera);
        const rn::Mat4 cw = rn::Extractor::world_matrix(world, sq.camera);
        auto sample_world = [&](const std::vector<std::uint8_t>& img, sc::Vec3 pt) -> const std::uint8_t* {
            const sc::Vec3 sp = rn::world_to_screen_point(c, cw, settings.width, settings.height, pt);
            const std::uint32_t sx = static_cast<std::uint32_t>(std::clamp(static_cast<int>(sp.x), 0, static_cast<int>(settings.width) - 1));
            const std::uint32_t sy = static_cast<std::uint32_t>(std::clamp(static_cast<int>(sp.y), 0, static_cast<int>(settings.height) - 1));
            return pixel(img, settings.width, sx, sy);
        };
        const std::uint8_t* p_left = sample_world(first, {-1.5f, -0.15f, 0.0f});
        const std::uint8_t* p_right = sample_world(first, {1.5f, -0.15f, 0.0f});
        const std::uint8_t* p_water = sample_world(first, {0.0f, 0.0f, 0.0f});
        std::printf("    stencil-queue %ux: left=(%u,%u,%u) right=(%u,%u,%u) water=(%u,%u,%u)\n",
                    msaa, p_left[0], p_left[1], p_left[2], p_right[0], p_right[1], p_right[2], p_water[0], p_water[1], p_water[2]);
        // Left cube is warm/shallowed, right cube is green-tinted by stencil Equal 8, open water is untouched blue.
        JAGE_CHECK(p_left[0] > p_left[2] + 15);
        JAGE_CHECK(p_right[1] > p_right[0] + 30 && p_right[1] > p_right[2] + 30);
        JAGE_CHECK(p_water[2] > p_water[0] + 10 && p_water[1] < p_right[1] - 40);

        const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/" + rn::stencil_queue_scene_reference_name(msaa, backend);
        if (jage::test::load_reference(ref_file, first, ref, rn::owns_reference(backend))) {
            const std::size_t diff = jage::rhi::compare_reference(first, ref, 4u);
            if (diff != 0) { std::printf("    stencil-queue %ux: %zu bytes differ\n", msaa, diff); jage::test::keep_actual(ref_file, first); }
            JAGE_CHECK(diff == 0);
        }

        // Without the overlay: right cube out of copy-depth, in copy-color.
        world.destroy(sq.overlay);
        world.advance_tick();
        std::vector<std::uint8_t> no_overlay;
        JAGE_CHECK(renderer.render_to_image(world, settings, no_overlay, error));
        const std::uint8_t* no_left = sample_world(no_overlay, {-1.5f, -0.15f, 0.0f});
        const std::uint8_t* no_right = sample_world(no_overlay, {1.5f, -0.15f, 0.0f});
        const std::uint8_t* no_water = sample_world(no_overlay, {0.0f, 0.0f, 0.0f});
        std::printf("    no-overlay %ux: left=(%u,%u,%u) right=(%u,%u,%u) water=(%u,%u,%u)\n",
                    msaa, no_left[0], no_left[1], no_left[2], no_right[0], no_right[1], no_right[2], no_water[0], no_water[1], no_water[2]);
        JAGE_CHECK(no_left[0] > no_right[0] + 100);
        JAGE_CHECK(no_right[1] > no_water[1] + 30);
    }
}

// Bug: water without the sea's cascades sampled bindless index 1 in their place, weighed by 0; a NaN there, or a texture a destroyed
// renderer left at index 1 on the Radeon, drew the water as one flat colour.
JAGE_TEST(urpshadersgpu, water_without_the_seas_cascades_reads_no_texture_in_their_place) {
    std::vector<std::uint8_t> frames[2];
    for (int k = 0; k < 2; ++k) {
        const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-index-one-test", false, "water without cascades");
        if (!dev) return;
        if (!dev->supports_format(jage::rhi::Format::D32FloatS8, jage::rhi::TextureUsage::DepthStencil)) { std::printf("    device lacks D32FloatS8: skipped\n"); return; }
        // the first texture after the device's own white takes index 1: zeros, then NaN
        const std::vector<std::uint16_t> texel(4, k == 0 ? std::uint16_t{0} : std::uint16_t{0x7E00});
        jage::rhi::TextureDesc td;
        td.format = jage::rhi::Format::RGBA16Float;
        td.usage = jage::rhi::TextureUsage::Sampled | jage::rhi::TextureUsage::Bindless;
        td.upload_state = jage::rhi::ResourceState::ShaderRead;
        td.name = "index-one";
        const jage::rhi::TextureHandle one = dev->create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(texel.data()), texel.size() * sizeof(std::uint16_t)));
        JAGE_CHECK(one.valid() && dev->bindless_index(one) == 1u);
        {
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error));
            jage::ecs::World world;
            rn::StencilQueueScene sq;
            JAGE_CHECK(rn::build_stencil_queue_scene(renderer, world, sq, error));
            const rn::RenderSettings settings = rn::stencil_queue_scene_settings(1);
            JAGE_CHECK(renderer.render_to_image(world, settings, frames[k], error));
            JAGE_CHECK(renderer.water_frame().cascades == 0);
        }
        dev->destroy(one);
    }
    std::size_t differ = 0;
    for (std::size_t i = 0; i + 4 <= std::min(frames[0].size(), frames[1].size()); i += 4) differ += std::memcmp(frames[0].data() + i, frames[1].data() + i, 4) != 0 ? 1u : 0u;
    std::printf("    pixels a NaN at index 1 changes: %zu of %zu\n", differ, frames[0].size() / 4);
    JAGE_CHECK(!frames[0].empty() && frames[0].size() == frames[1].size() && differ == 0);
}

JAGE_TEST(urpshadersgpu, terrain_lit_specular_off_suppresses_grazing_sun_and_env_specular) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "TerrainLit specular_off")) return;
    rn::Renderer& renderer = sh.renderer();
    std::string error;
    std::map<std::string, jage::assets::Image> images;
    images["black"] = solid_image(8, 0.0f, 0.0f, 0.0f, 1.0f);
    auto control = [](std::uint8_t r, std::uint8_t g) {
        jage::assets::Image c;
        c.width = c.height = 8;
        c.pixels.assign(8 * 8 * 4, 0);
        for (std::size_t p = 0; p < c.pixels.size(); p += 4) { c.pixels[p] = r; c.pixels[p + 1] = g; }
        return c;
    };
    images["c_full"] = control(255, 0);
    images["c_half"] = control(128, 128);
    const rn::MaterialTextureLoader load = [&images](const std::string& ref, jage::assets::Image& img) {
        const auto it = images.find(ref);
        if (it == images.end()) return false;
        img = it->second;
        return true;
    };
    std::vector<std::string> issues;
    const std::uint32_t ground = renderer.meshes().add_primitive("terrain-specoff-ground", rn::make_terrain_mesh(40, 40, 8, 0));
    int n = 0;
    auto render_grazing = [&](bool spec_off0, bool spec_off1, const char* ctrl, float basemap_dist, float& out_luma) {
        QuadScene qs;
        qs.make_camera({0, 1.5f, 10.0f}, rn::quat_from_euler_degrees(-8.53f, 0, 0), {0, 0, 0, 1});
        const jage::ecs::TypeId ltypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = qs.world.create(ltypes);
        qs.world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-8.53f, 180, 0);
        rn::Light* l = qs.world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1.5f); l->shadows = false;
        const jage::ecs::TypeId etypes[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity env_e = qs.world.create(etypes);
        rn::Environment* env = qs.world.get<rn::Environment>(env_e);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0.4f, 0.5f, 0.7f, 1.0f};
        env->reflection_intensity = 1.0f;

        rn::MaterialAsset t;
        t.shader = "TerrainLit";
        t.terrain.terrain_size = {40, 40};
        t.terrain.basemap_distance = basemap_dist;
        t.terrain.basemap_resolution = 32;
        for (int i = 0; i < 2; ++i) {
            rn::TerrainLayerProperties lp;
            lp.tile_size = {4, 4};
            lp.smoothness = 0.9f;
            lp.metallic = 0.0f;
            lp.specular_off = (i == 0) ? spec_off0 : spec_off1;
            t.terrain.layers.push_back(lp);
            t.textures["_Splat" + std::to_string(i)] = "black";
        }
        t.textures["_Control"] = ctrl;
        const std::uint32_t mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "tlso-" + std::to_string(n++), t, load, issues);
        (void)qs.add(renderer, {0, 0, 0}, ground, mat);
        std::vector<float> hdr;
        JAGE_CHECK(renderer.render_to_float(qs.world, small_settings(), hdr, error));
        const std::size_t idx = (32u * 64u + 32u) * 4u;
        out_luma = 0.2126f * hdr[idx] + 0.7152f * hdr[idx + 1] + 0.0722f * hdr[idx + 2];
    };

    float splat_on = 0, splat_off = 0, splat_blend = 0, base_on = 0, base_off = 0;
    render_grazing(false, false, "c_full", 1000.0f, splat_on);
    render_grazing(true, true, "c_full", 1000.0f, splat_off);
    render_grazing(true, false, "c_half", 1000.0f, splat_blend);
    render_grazing(false, false, "c_full", 0.0f, base_on);
    render_grazing(true, true, "c_full", 0.0f, base_off);
    std::printf("    TerrainLit specular_off grazing: splat_on=%.4f splat_off=%.5f blend=%.4f base_on=%.4f base_off=%.5f\n",
                static_cast<double>(splat_on), static_cast<double>(splat_off), static_cast<double>(splat_blend),
                static_cast<double>(base_on), static_cast<double>(base_off));
    JAGE_CHECK(issues.empty());
    JAGE_CHECK(splat_on > 0.25f);
    JAGE_CHECK(splat_off < 1e-4f);
    const float mid = 0.5f * (splat_on + splat_off);
    JAGE_CHECK(std::fabs(splat_blend - mid) <= 0.15f * (splat_on - splat_off));
    JAGE_CHECK(base_on > 0.25f);
    JAGE_CHECK(base_off < 1e-4f);
}

namespace {
// Integrate the GGX half vectors directly, independently of the shader fit (manual 15, "Lighting model").
float white_environment(float nv, float roughness, float reflectance) {
    constexpr double pi = 3.141592653589793;
    constexpr int slopes = 128, angles = 64;
    const double alpha = static_cast<double>(roughness), f0 = static_cast<double>(reflectance);
    const double v = std::abs(static_cast<double>(nv)), vx = std::sqrt(1 - v * v);
    const auto smith = [alpha](double n) { return std::sqrt(n * n + alpha * alpha * (1 - n * n)); };
    double sum = 0;
    for (int i = 0; i < slopes; ++i) {
        const double u = (i + 0.5) * (pi / 2) / slopes;
        const double slope = alpha * std::tan(u), nh = 1 / std::sqrt(1 + slope * slope);
        for (int j = 0; j < angles; ++j) {
            const double vh = nh * (v + vx * slope * std::cos((j + 0.5) * pi / angles));
            const double nl = 2 * vh * nh - v;
            if (nl <= 0) continue;
            const double fresnel = f0 + (1 - f0) * std::pow(1 - vh, 5);
            sum += std::sin(2 * u) * fresnel * (2 * nl * vh / nh) / (nl * smith(v) + v * smith(nl));
        }
    }
    return static_cast<float>(sum * (pi / 2) / (slopes * angles));
}
}  // namespace

// A leaf's shading normal may point away from the camera: the plate then reflects as its mirror image does, not at the grazing reflectance.
JAGE_TEST(urpshadersgpu, a_plate_whose_normal_points_away_reflects_by_its_angle_not_at_grazing_strength) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "URP shaders")) return;
    rn::Renderer& renderer = sh.renderer();
    rn::DiffusionProfile profile;
    profile.scatter_distance = 0.004f;
    renderer.materials().bind_diffusion_profile("profiles/away.diffusion.json", profile, &renderer.textures());
    std::vector<std::string> issues;
    std::string error;
    const float smooth = 0.6f, coat_smooth = 0.7f;
    struct Gloss { float r, r2; };
    auto gloss = [](float perceptual) { const float r = std::max(perceptual * perceptual, 0.0078125f); return Gloss{r, std::max(r * r, 6.103515625e-5f)}; };
    // the base under a coat of index 1.5: its lobe widened, its F0 of 0.04 gone (manual 15, "Clear coat F0")
    const float alpha = (1 - smooth) * (1 - smooth), variance = 2.0f / (alpha * alpha) - 2.0f;
    const Gloss base = gloss(1 - smooth), over = gloss(1 - coat_smooth), under = gloss(std::sqrt(std::sqrt(2.0f / (variance / 2.25f + 2.0f))));
    auto material = [&](const char* name, const char* shader, float albedo) {
        rn::MaterialAsset m;
        m.name = name; m.shader = shader;
        m.surface.base_color = {albedo, albedo, albedo, 1};
        m.surface.smoothness = smooth;
        m.surface.environment_reflections = false;  // the reflection is the flat ambient colour in every direction
        return m;
    };
    auto coated = [&](const char* name, float albedo) {
        rn::MaterialAsset m = material(name, "ComplexLit", albedo);
        m.surface.clear_coat = true; m.surface.clear_coat_mask = 1; m.surface.clear_coat_smoothness = coat_smooth;
        return m;
    };
    rn::MaterialAsset skin = material("away-skin", "Lit", 0);
    skin.surface.skin = true;
    skin.surface.diffusion_profile = jage::schema::intern("profiles/away.diffusion.json");
    skin.surface.skin_lobe_sharp = skin.surface.skin_lobe_broad = skin.surface.skin_lobe_mix = 1;
    auto add = [&](const rn::MaterialAsset& m) { return rn::add_material_asset(renderer.materials(), renderer.textures(), m.name, m, {}, issues); };
    const std::uint32_t m_lit = add(material("away-lit", "Lit", 0)), m_coat = add(coated("away-coat", 0)), m_skin = add(skin), m_direct = add(coated("away-direct", 0.5f));
    const float grey = quantised(0.5f);
    for (const float nv : {0.5f, -0.5f, -0.9f}) {
        const float nx = std::sqrt(1 - nv * nv), edge = std::pow(1 - std::fabs(nv), 5.0f);
        jage::assets::MeshPrimitive plate = rn::make_plane(6, 1);
        for (auto& n : plate.normals) n = {nx, nv, 0};
        const std::string key = "away-plate" + std::to_string(nv);
        const std::uint32_t mesh = renderer.meshes().add_primitive(key, plate);
        auto check = [&](std::uint32_t m, bool sun, float expect, const char* what) {
            TopDown td(sun ? sc::Color{0, 0, 0, 1} : sc::Color{1, 1, 1, 1});
            if (!sun) td.qs.world.get<rn::Environment>(td.environment)->reflection_intensity = 1;
            (void)td.qs.add(renderer, {0, 0, 0}, mesh, m);
            if (sun) {  // along the ground: L is +x, so the turned plate is lit and L.H is that of 45 degrees
                const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
                const jage::ecs::Entity e = td.qs.world.create(types);
                td.qs.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(0, 90, 0);
                rn::Light* l = td.qs.world.get<rn::Light>(e);
                l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1); l->shadows = false;
            }
            td.qs.world.advance_tick();
            rn::RenderSettings settings = center_settings();
            settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;  // the plate's own plane hides part of a turned normal's hemisphere
            std::vector<std::uint8_t> img;
            JAGE_CHECK(renderer.render_to_image(td.qs.world, settings, img, error));
            const float rgb[3] = {expect, expect, expect};
            const std::string label = std::string(what) + " at N.V " + std::to_string(nv);
            JAGE_CHECK(close_to(centre(img), rgb, 2, label.c_str()));
        };
        const float sky = 0.12f + 0.88f * (0.5f + 0.5f * nv);  // without dynamic GI the ground hides the lower hemisphere (clipmap_diffuse_visibility)
        const float f_base = sky * white_environment(nv, base.r, 0.04f);
        check(m_lit, false, f_base, "lit, ambient");
        check(m_skin, false, f_base, "skin, ambient");
        const float through = 1 - (0.04f + 0.96f * edge), f_coat = sky * white_environment(nv, over.r, 0.04f);
        check(m_coat, false, sky * white_environment(nv, under.r, 0) * through + f_coat, "coat, ambient");
        const float nh = std::max(0.0f, (nx + nv) / std::sqrt(2.0f)), lobe = 1 - nh * nh * (1 - over.r2);
        const float coat_lobe = 0.04f * over.r2 / (lobe * lobe * 0.5f * (over.r * 4 + 2));
        check(m_direct, true, (grey * 0.96f * through + coat_lobe) * nx, "coat, one light");
    }
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(urpshadersgpu, low_profile_tests_restore_the_previous_default_profile) {
    const std::string saved = jage::shaders::default_profile();
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{saved};
    for (const auto& [name, fn] : std::initializer_list<std::pair<const char*, void (*)()>>{
             {"urpshadersgpu.the_low_profile_terrain_reads_no_mask_maps_and_still_blends_by_height",
              &jage_test_urpshadersgpu_the_low_profile_terrain_reads_no_mask_maps_and_still_blends_by_height},
             {"urpshadersgpu.the_low_profile_particles_read_neither_camera_texture_in_a_frame_with_the_copies",
              &jage_test_urpshadersgpu_the_low_profile_particles_read_neither_camera_texture_in_a_frame_with_the_copies},
         }) {
        jage::shaders::set_default_profile("low");
        fn();
        const std::string after = jage::shaders::default_profile();
        if (after != "low") std::printf("    %s left default_profile \"%s\" instead of \"low\"\n", name, after.c_str());
        JAGE_CHECK(after == "low");
    }
}

JAGE_TEST(urpshaders, runtime_levels_follow_projected_error_in_view_pixels) {
    rn::DynamicMesh m;
    rn::RenderSettings s;
    m.set_lod_curve({2, 15});
    for (const std::uint32_t h : {540u, 1440u}) {
        s.height = h;
        s.mesh_lod_threshold = h == 540 ? 2.0f : 1.0f;
        const float fraction = m.lod_fraction(3) / rn::mesh_lod_scale(s);
        const float projected = fraction * static_cast<float>(h);
        std::printf("    view %u lines, diameter %.4f px, 1/64 error %.4f px\n", h, static_cast<double>(projected), static_cast<double>(projected / 64));
        JAGE_CHECK(near(projected / 64, s.mesh_lod_threshold));
        JAGE_CHECK(near(2 * m.lod_fraction(3), m.lod_fraction(1)));
    }
    m.set_lod_curve({-1, 8});
    JAGE_CHECK(m.lod_fraction(0) > m.lod_fraction(1) && m.lod_fraction(1) > m.lod_fraction(2));
    m.set_lod_curve({0, std::numeric_limits<float>::infinity()});
    JAGE_CHECK(std::isfinite(m.lod_fraction(0)) && m.lod_fraction(1) > 0);
    m.set_lod_curve({1, 1000});
    JAGE_CHECK(std::isfinite(m.lod_fraction(1) * m.lod_fraction(1)));
}

JAGE_TEST(urpshaders, masks_keep_equal_channels_and_simple_lit_keeps_coverage) {
    namespace a = jage::assets;
    a::Image img;
    img.width = 3; img.height = 1;
    img.pixels = {127,127,127,0, 0,254,1,1, 255,0,2,2};
    a::apply_alpha_source(img, a::AlphaSource::GrayScale);
    JAGE_CHECK(img.pixels[3] == 127 && img.pixels[7] == 85 && img.pixels[11] == 85);
    a::apply_alpha_source(img, a::AlphaSource::None);
    JAGE_CHECK(img.pixels[3] == 255 && img.pixels[7] == 255 && img.pixels[11] == 255);
    for (const bool particle : {false,true}) {
        rn::MaterialAsset asset;
        asset.shader = particle ? "ParticlesSimpleLit" : "SimpleLit";
        asset.surface.base_color.a = asset.particle.base_color.a = 0.75f;
        asset.surface.smoothness = asset.particle.smoothness = 0.25f;
        asset.surface.smoothness_channel = asset.particle.smoothness_source = rn::SmoothnessChannel::AlbedoAlpha;
        asset.surface.surface = asset.particle.surface = rn::SurfaceType::Opaque;
        JAGE_CHECK(asset.record().base_color[3] == 0.25f);
        asset.surface.surface = asset.particle.surface = rn::SurfaceType::Transparent;
        const auto glass = asset.record();
        JAGE_CHECK(glass.base_color[3] == 0.75f && glass.specular_color[3] == 0.25f);
    }
    JAGE_CHECK(static_cast<int>(rn::RenderPassEvent::BeforeRendering) == 0);
    JAGE_CHECK(static_cast<int>(rn::RenderPassEvent::AfterReconstruction) == 560);
    JAGE_CHECK(static_cast<int>(rn::RenderPassEvent::AfterRendering) == 1000);
}

JAGE_TEST(urpshadersgpu, extinction_is_per_metre_for_both_environment_and_override) {
    auto& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "fog extinction")) return;
    auto& renderer = sh.renderer();
    rn::MaterialAsset paint;
    paint.shader = "Unlit";
    paint.surface.base_color = {0.6f,0.6f,0.6f,1};
    const auto plane = renderer.meshes().add_primitive("extinction-plane", rn::make_plane(6,1));
    std::vector<std::string> issues;
    const auto material = rn::add_material_asset(renderer.materials(), renderer.textures(), "extinction", paint, {}, issues);
    TopDown td({0,0,0,1});
    auto& qs = td.qs;
    (void)qs.add(renderer, {}, plane, material);
    auto* env = qs.world.get<rn::Environment>(td.environment);
    env->fog_mode = rn::FogMode::Exponential;
    env->fog_color = {0,0,0,1};
    env->fog_density = 0.25f;
    const float z = 4 - qs.world.get<rn::Camera>(qs.camera)->near_plane;
    std::string err;
    auto draw = [&]() {
        qs.world.advance_tick();
        std::vector<float> out;
        JAGE_CHECK(renderer.render_to_float(qs.world, center_settings(), out, err));
        return out.empty() ? -1.0f : out[(32 * 65 + 32) * 4];
    };
    env->fog = false;
    const float clear = draw();
    JAGE_CHECK(clear > 0.1f);
    env->fog = true;
    const float regular = draw() / clear;
    rn::FrameOverride frame;
    frame.active = frame.fog = true;
    frame.fog_density = env->fog_density;
    renderer.set_frame_override(frame);
    const float given = draw() / clear;
    renderer.set_frame_override({});
    const float expected = std::exp(-frame.fog_density * z);
    std::printf("    exponential z %.3f density %.3f: surface %.6f presented %.6f expected %.6f\n", static_cast<double>(z), static_cast<double>(frame.fog_density), static_cast<double>(regular), static_cast<double>(given), static_cast<double>(expected));
    JAGE_CHECK(near(regular, expected, 0.002f));
    JAGE_CHECK(near(given, expected, 0.002f));
}

namespace {
std::uint64_t ball_levels(rn::Renderer& renderer, std::string_view name, float bias) {
    const auto id = renderer.create_mesh(name);
    auto& mesh = *renderer.dynamic_mesh(id);
    std::vector<sc::Vec3> pos, normals;
    std::vector<sc::Vec2> uv;
    std::vector<std::uint32_t> indices;
    std::vector<rn::LodRange> lods;
    for (const std::uint32_t count : {64u, 20u, 8u}) {
        const auto ball = rn::make_sphere(1, count, count / 2);
        const auto start = static_cast<std::uint32_t>(pos.size());
        for (auto v : ball.positions) pos.push_back({v.x, v.y, v.z});
        for (auto v : ball.normals) normals.push_back({v.x, v.y, v.z});
        for (auto v : ball.uv0) uv.push_back({v.x, v.y});
        lods.push_back({static_cast<std::uint32_t>(indices.size()), static_cast<std::uint32_t>(ball.indices.size())});
        for (auto index : ball.indices) indices.push_back(start + index);
    }
    JAGE_CHECK(mesh.set_positions(pos) && mesh.set_normals(normals) && mesh.set_uvs(0, uv) && mesh.set_indices(indices));
    mesh.set_lod_count(3);
    JAGE_CHECK(mesh.set_lods(0, lods));
    mesh.set_lod_curve({1, bias});
    return id;
}
void put_ball(QuadScene& qs, rn::Renderer& renderer, std::uint64_t mesh, std::uint32_t mat, float x, float scale, float fade) {
    const auto obj = qs.world.create<jage::scene::Transform,rn::MeshRenderer>();
    auto* t = qs.world.get<jage::scene::Transform>(obj);
    t->position = {x,0,0};
    t->scale = {scale,scale,scale};
    auto* mr = qs.world.get<rn::MeshRenderer>(obj);
    mr->mesh.id = mesh;
    mr->material.id = qs.next++;
    mr->lod_fade_width = fade;
    renderer.bind_material(mr->material.id,mat);
    qs.world.advance_tick();
}
}

JAGE_TEST(urpshadersgpu, moving_across_runtime_levels_draws_both_fade_bands) {
    auto& sh = shared();
    if (!jage::test::require_graphics_device(sh.device, "runtime levels")) return;
    auto& renderer = sh.renderer();
    QuadScene qs;
    qs.make_camera({0,0,4},{},{0,0,0,1});
    rn::MaterialAsset paint;
    paint.shader = "Unlit";
    std::vector<std::string> issues;
    const auto mat = rn::add_material_asset(renderer.materials(), renderer.textures(), "band-white", paint, {}, issues);
    put_ball(qs, renderer, ball_levels(renderer, "band", 8), mat, 0, 1, 0.5f);
    auto s = small_settings();
    s.width = 320; s.height = 180; s.cull_stage = rn::CullStage::Cpu;
    s.mesh_lod_threshold = 1; s.lod_cross_fade = true;
    std::string error;
    std::vector<std::uint8_t> px;
    for (float distance : {4.0f,5.25f,5.9f,8.0f,10.5f,11.8f,15.0f}) {
        qs.world.get<jage::scene::Transform>(qs.camera)->position.z = distance;
        qs.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(qs.world,s,px,error));
        const auto& st = renderer.stats();
        const float pixels = std::sqrt(3.0f) * 180 / (distance * std::tan(20.0f * 3.14159265f / 180));
        const std::size_t level = pixels >= 128 ? 0u : (pixels >= 64 ? 1u : 2u);
        const bool fading = (level == 0 && pixels < 192) || (level == 1 && pixels < 96);
        std::printf("    distance %.2f projected %.2f px level %zu fading %u visible %u\n", static_cast<double>(distance), static_cast<double>(pixels), level, st.lod_fading, st.visible);
        JAGE_CHECK(st.lod_histogram.size() > level && st.lod_histogram[level] == 1);
        JAGE_CHECK(st.lod_fading == (fading ? 1u : 0u));
    }
}
