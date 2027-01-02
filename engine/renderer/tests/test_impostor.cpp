#include "jage/renderer/impostor_scene.hpp"
// Impostors (manual chapter 15, "Impostors"): the component, the bake, the CLI and, on a GPU, LOD, views and shadows.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>

#include "jage/assets/image.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/core/work.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/terrain/render.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "fill_shadow.hpp"
#include "jage/test/tolerance.hpp"

#include "free_memory.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#ifdef __APPLE__
#include "../../rhi/src/metal/metal_faults.hpp"
#endif

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace rn = jage::renderer;
namespace a = jage::assets;
namespace p = jage::platform;

namespace {
// One device and one desktop renderer for the process of the impostorgpu suite; a case takes a world of its own and asset keys of its own.
struct Shared {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Shared() {
        device = jage::test::try_create_native_device("impostor-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        JAGE_CHECK(renderer->init(error));
    }
};
Shared& shared() {
    static Shared s;
    return s;
}
// A bake and its GPU encoding, made once per process for a part and its settings
struct Baked {
    a::ImpostorBlob blob;
    a::ImpostorTextures textures;
};
std::string bake_key(const std::string& tag, const a::ImpostorSettings& bake) {
    return tag + "/" + std::to_string(bake.frames) + "x" + std::to_string(bake.frame_size) + "/" + std::to_string(static_cast<int>(bake.layout));
}
const Baked* bake_once(const std::string& tag, const a::ImpostorPart& part, const a::ImpostorSettings& bake, std::string& error) {
    static std::map<std::string, Baked> cache;
    const std::string key = bake_key(tag, bake);
    const auto found = cache.find(key);
    if (found != cache.end()) return &found->second;
    Baked b;
    if (!a::bake_impostor(std::span<const a::ImpostorPart>(&part, 1), bake, b.blob, error)) return nullptr;
    if (!a::encode_impostor_textures(b.blob, jage::shaders::default_profile(), b.textures, error)) return nullptr;
    return &cache.emplace(key, std::move(b)).first->second;
}
// One object at the origin drawn through its impostor (screen fraction 1: always), a sun, a camera at `eye` looking at `target`
struct Single {
    jage::ecs::Entity object, camera, sun;
    std::uint32_t mesh = 0, material = 0, impostor = 0xFFFFFFFFu;
    std::uint64_t mesh_id = 0, material_id = 0;
};
jage::schema::Quat look_rotation(jage::schema::Vec3 eye, jage::schema::Vec3 target) {
    // the camera looks down -z: yaw about y, then pitch about x
    const float dx = target.x - eye.x, dy = target.y - eye.y, dz = target.z - eye.z;
    const float yaw = std::atan2(-dx, -dz) * 57.29578f, pitch = std::atan2(dy, std::sqrt(dx * dx + dz * dz)) * 57.29578f;
    return rn::quat_from_euler_degrees(pitch, yaw, 0);
}
// The part, its bake and its bindings go into the renderer once per tag and bake (the key of the stores and of the binding ids); the world is new each call.
bool build_single(rn::Renderer& r, jage::ecs::World& world, Single& out, const std::string& tag, const a::ImpostorPart& part, const a::ImpostorSettings& bake, jage::schema::Vec3 eye, jage::schema::Vec3 target, float fraction, std::string& error) {
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    static std::map<std::string, Single> registered;
    rn::Impostor c;
    c.screen_fraction = fraction;
    const std::string registration = bake_key(tag, bake);
    const auto found = registered.find(registration);
    if (found != registered.end()) {
        out = found->second;
    } else {
        const Baked* baked = bake_once(tag, part, bake, error);
        if (baked == nullptr) return false;
        const std::string key = "single/" + registration;
        out.mesh = r.meshes().add_primitive(key + "/mesh", part.mesh);
        rn::GpuMaterial m;
        m.base_color[0] = part.surface.base_color[0]; m.base_color[1] = part.surface.base_color[1]; m.base_color[2] = part.surface.base_color[2];
        m.smoothness = part.surface.smoothness;
        m.sampler = r.textures().sampler();
        if (!part.surface.base_map.pixels.empty()) m.base_map = r.textures().add_rgba8(key + "/base", part.surface.base_map.width, part.surface.base_map.height, part.surface.base_map.pixels, true);
        if (part.surface.alpha_clip) { m.flags |= rn::kAlphaClip; m.alpha_cutoff = part.surface.cutoff; }
        if (!part.surface.flip_back_normals) m.features |= rn::GpuMaterial::kFeatureKeepBackNormals;
        for (int wi = 0; wi < 3; ++wi) m.wind[wi] = part.surface.wind[wi];
        out.material = r.materials().add(key + "/material", m, "Lit", false, part.surface.double_sided);
        out.impostor = r.add_impostor(key + "/impostor", baked->blob, baked->textures, r.materials().record(out.material));
        if (out.impostor == 0xFFFFFFFFu) { error = "impostor upload failed"; return false; }
        out.mesh_id = 11 + 2 * registered.size();
        out.material_id = out.mesh_id + 1;
        r.bind_mesh(out.mesh_id, out.mesh);
        r.bind_material(out.material_id, out.material);
        r.bind_impostor(rn::impostor_key(out.mesh_id, out.material_id, c), out.impostor);
        registered.emplace(registration, out);
    }
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
    out.object = world.create(types);
    world.get<rn::MeshRenderer>(out.object)->mesh.id = out.mesh_id;
    world.get<rn::MeshRenderer>(out.object)->material.id = out.material_id;
    *world.get<rn::Impostor>(out.object) = c;
    const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    out.sun = world.create(lt);
    world.get<jage::scene::Transform>(out.sun)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
    rn::Light* sun = world.get<rn::Light>(out.sun);
    sun->kind = rn::LightKind::Directional; rn::set_reference_intensity(*sun, 2); sun->shadows = false;
    const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    out.camera = world.create(ct);
    world.get<jage::scene::Transform>(out.camera)->position = eye;
    world.get<jage::scene::Transform>(out.camera)->rotation = look_rotation(eye, target);
    rn::Camera* cam = world.get<rn::Camera>(out.camera);
    cam->fov = 30; cam->clear_flags = rn::CameraClearFlags::SolidColor; cam->clear_color = {0, 0, 0, 1}; cam->msaa = 1;
    world.advance_tick();
    return true;
}
// A unit cube with a colour per face (+X red, -X cyan, +Y green, -Y magenta, +Z blue, -Z yellow), a 6 x 1 palette
a::ImpostorPart coloured_cube() {
    a::ImpostorPart part;
    a::MeshPrimitive& p = part.mesh;
    p = rn::make_cube(1);
    const std::uint8_t palette[6][3] = {{255, 0, 0}, {0, 255, 255}, {0, 255, 0}, {255, 0, 255}, {0, 0, 255}, {255, 255, 0}};
    a::Image& img = part.surface.base_map;
    img.width = 6; img.height = 1; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    for (const auto& c : palette) { img.pixels.push_back(c[0]); img.pixels.push_back(c[1]); img.pixels.push_back(c[2]); img.pixels.push_back(255); }
    part.surface.base_sampler.filter = a::TextureFilter::Point;
    for (std::size_t i = 0; i < p.uv0.size(); ++i) p.uv0[i] = {(static_cast<float>(i / 4) + 0.5f) / 6.0f, 0.5f};
    return part;
}
// pixels that differ from the clear colour (black): the object's coverage
std::size_t covered(const std::vector<std::uint8_t>& img) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < img.size(); i += 4) if (img[i] + img[i + 1] + img[i + 2] > 6) ++n; return n; }
}  // namespace

JAGE_TEST(impostor, component_settings_and_the_tree_bake) {
    rn::link_renderer_components();
    const jage::schema::Type* t = jage::schema::find_type("Impostor");
    JAGE_CHECK(t != nullptr && t->fields.size() == 4);
    // the profile keys: defaults, a round trip, the low profile's budget, a refused frame size
    rn::RenderSettings s;
    std::vector<std::string> issues;
    jage::core::json::Value v;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "impostors": false, "impostor_blend": false, "impostor_parallax": false, "impostor_march_steps": 6, "impostor_transmission": false, "impostor_wind": false, "impostor_cross_fade": false, "impostor_frames": 16, "impostor_frame_size": 256 })", v, perr));
    rn::render_settings_from_json(v, s, issues);
    JAGE_CHECK(issues.empty() && !s.impostors && !s.impostor_blend && !s.impostor_parallax && s.impostor_march_steps == 6 && !s.impostor_transmission && !s.impostor_wind && !s.impostor_cross_fade && s.impostor_frames == 16 && s.impostor_frame_size == 256);
    rn::RenderSettings back;
    rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
    JAGE_CHECK(issues.empty() && !back.impostors && back.impostor_frames == 16 && back.impostor_frame_size == 256);
    JAGE_CHECK(jage::core::json::parse(R"({ "impostor_frame_size": 100 })", v, perr));
    rn::render_settings_from_json(v, s, issues);
    JAGE_CHECK(issues.size() == 1 && s.impostor_frame_size == 256);
    const rn::RenderSettings sw = rn::impostor_scene_settings("low");
    JAGE_CHECK(sw.impostor_frames == 8 && sw.impostor_frame_size == 64 && !sw.impostor_blend && !sw.impostor_parallax && sw.impostor_march_steps == 0);
    // a component's 0 takes the profile's values
    rn::Impostor c;
    JAGE_CHECK(rn::impostor_settings(c, sw).frames == 8 && rn::impostor_settings(c, sw).frame_size == 64);
    c.frames = 6; c.frame_size = 32; c.layout = a::ImpostorLayout::Sphere;
    const a::ImpostorSettings cs = rn::impostor_settings(c, sw);
    JAGE_CHECK(cs.frames == 6 && cs.frame_size == 32 && cs.layout == a::ImpostorLayout::Sphere);
    // the key: mesh, material and bake settings; never 0
    rn::Impostor d;
    JAGE_CHECK(rn::impostor_key(1, 2, d) != 0 && rn::impostor_key(1, 2, d) == rn::impostor_key(1, 2, d) && rn::impostor_key(1, 2, d) != rn::impostor_key(1, 3, d) && rn::impostor_key(1, 2, d) != rn::impostor_key(1, 2, c));
    d.screen_fraction = 0.5f;  // the fraction is not a bake input
    JAGE_CHECK(rn::impostor_key(1, 2, d) == rn::impostor_key(1, 2, rn::Impostor{}));
    // the tree: one primitive, one material; two bakes in one run are the same bytes, the atlas lies within 2 levels of its reference
    const a::ImpostorPart tree = rn::make_impostor_tree();
    JAGE_CHECK(tree.mesh.indices.size() == 46 * 3 && tree.surface.alpha_clip && tree.surface.double_sided);
    a::ImpostorSettings bake;
    bake.frames = 8;
    bake.frame_size = 64;
    a::ImpostorBlob blob, again;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&tree, 1), bake, blob, error));
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&tree, 1), bake, again, error));
    std::printf("    tree impostor 8 x 64: %u texels covered\n", blob.covered_texels);
    JAGE_CHECK(a::serialize_impostor(blob) == a::serialize_impostor(again));
    std::vector<std::uint8_t> atlas;
    for (const std::vector<std::uint8_t>* channels : {&blob.albedo, &blob.normal, &blob.depth, &blob.surface, &blob.emission}) atlas.insert(atlas.end(), channels->begin(), channels->end());
    std::vector<std::uint8_t> reference;
    if (jage::test::read_u8_reference(std::string(JAGE_RENDERER_REFS) + "/impostor/tree_atlas.u8", atlas, reference)) {
        JAGE_CHECK(reference.size() == atlas.size());
        const std::size_t texels = std::min(reference.size(), atlas.size()) / 4;
        std::size_t off = 0;
        for (std::size_t i = 0; i < texels; ++i)
            off += jage::test::compare_within(std::span<const std::uint8_t>(atlas).subspan(i * 4, 4), std::span<const std::uint8_t>(reference).subspan(i * 4, 4), 2).count != 0 ? 1u : 0u;
        std::printf("    tree atlas: %zu of %zu texels beyond 2 levels of the reference\n", off, texels);
        JAGE_CHECK(off * 1000 <= texels);
    }
    // two encodings in one run are the same bytes; the BC encoders' pins across machines are in assets.digest
    a::ImpostorTextures textures, textures_again;
    JAGE_CHECK(a::encode_impostor_textures(blob, "", textures, error) && a::encode_impostor_textures(blob, "", textures_again, error));
    std::printf("    tree textures: %llu bytes\n", static_cast<unsigned long long>(a::impostor_texture_bytes(textures)));
    JAGE_CHECK(a::serialize_impostor_textures(textures) == a::serialize_impostor_textures(textures_again));
}

JAGE_TEST(impostor, the_bake_reads_material_inputs_and_names_what_it_drops) {
    rn::GpuMaterial m;
    m.base_color[0] = 0.5f; m.metallic = 0.3f; m.smoothness = 0.7f; m.occlusion_strength = 0.4f; m.normal_scale = 2; m.alpha_cutoff = 0.3f; m.parallax = 0.02f;
    m.tiling_offset[0] = 2; m.tiling_offset[3] = 0.25f;
    m.detail_tiling_offset[0] = 4;
    m.flags = rn::kAlphaClip | rn::kSmoothnessAlbedoAlpha;
    std::vector<std::string> issues;
    a::Image detail;
    detail.width = detail.height = 2; detail.pixels.assign(16, 128);
    rn::ImpostorMaps maps;
    maps.detail_albedo = &detail;
    a::ImpostorSurface s = rn::impostor_surface(m, true, maps, &issues);
    JAGE_CHECK(s.parallax_channel == 1);
    m.features |= rn::GpuMaterial::kFeatureParallaxMask;
    JAGE_CHECK(rn::impostor_surface(m, true, maps, &issues).parallax_channel == 2);
    m.features &= ~rn::GpuMaterial::kFeatureParallaxMask;
    JAGE_CHECK(s.parallax_surface == 0.5f && s.parallax_ratio == 1);
    m.set_parallax_place(0.75f, 0.5f);
    JAGE_CHECK(rn::impostor_surface(m, true, maps, &issues).parallax_surface == 0.75f && rn::impostor_surface(m, true, maps, &issues).parallax_ratio == 0.5f);
    JAGE_CHECK(issues.empty() && s.base_color[0] == 0.5f && s.metallic == 0.3f && s.smoothness == 0.7f && s.occlusion_strength == 0.4f && s.normal_scale == 2 && s.cutoff == 0.3f && s.parallax == 0.02f);
    JAGE_CHECK(s.alpha_clip && s.double_sided && s.smoothness_from_albedo_alpha && !s.specular_workflow && s.tiling_offset[0] == 2 && s.tiling_offset[3] == 0.25f);
    JAGE_CHECK(s.detail && !s.detail_scaled && s.detail_tiling_offset[0] == 4 && s.detail_albedo_map.width == 2 && !s.detail_albedo_map.srgb);  // the detail albedo map is linear
    // emission and the specular workflow are baked; transparency, Simple Lit's model and the clear coat are named
    m.flags = rn::kTransparent | rn::kSpecularWorkflow | rn::kSimpleLit | rn::kClearCoat;
    m.emission_color[0] = 1; m.emission_color[1] = 0.5f; m.emission_color[3] = 2;
    m.specular_color[0] = 0.7f;
    s = rn::impostor_surface(m, false, rn::ImpostorMaps{}, &issues);
    JAGE_CHECK(issues.size() == 3 && s.specular_workflow && s.specular_color[0] == 0.7f && !s.alpha_clip && s.emission[0] == 2 && s.emission[1] == 1 && s.emission[2] == 0);
    // a material asset: the surface family with its maps through the loader
    rn::MaterialAsset asset;
    asset.shader = "Lit";
    asset.textures["_BaseMap"] = "textures/leaf.png";
    asset.textures["_DetailAlbedoMap"] = "textures/leaf.png";
    a::Image leaf;
    leaf.width = leaf.height = 2; leaf.pixels.assign(16, 200);
    const rn::MaterialTextureLoader load = [&](const std::string& ref, a::Image& img) { if (ref != "textures/leaf.png") return false; img = leaf; return true; };
    std::string error;
    issues.clear();
    JAGE_CHECK(rn::impostor_surface(asset, load, s, issues, error) && s.base_map.width == 2 && s.base_map.srgb && s.detail);
    asset.textures["_BumpMap"] = "textures/missing.png";
    JAGE_CHECK(!rn::impostor_surface(asset, load, s, issues, error) && error.find("_BumpMap") != std::string::npos);
    // each map's sampler state from its texture's import settings: a clamped, point-filtered card
    rn::MaterialAsset cover;
    cover.shader = "Lit";
    cover.textures["_BaseMap"] = "textures/leaf.png";
    a::SamplerSettings clamped;
    clamped.filter = a::TextureFilter::Point;
    clamped.wrap_u = clamped.wrap_v = a::TextureWrap::Clamp;
    clamped.mip_bias = -0.5f;
    const rn::MaterialTextureImportLoader load_import = [&](const std::string& ref, rn::MaterialTextureImport& imp) { if (ref != "textures/leaf.png") return false; imp.sampler = clamped; imp.mips.alpha_transparency = true; return true; };
    JAGE_CHECK(rn::impostor_surface(cover, load, s, issues, error, load_import) && s.base_sampler == clamped && s.normal_sampler == a::SamplerSettings{});
    JAGE_CHECK(s.mips[0].alpha_transparency && s.mips[3] == a::MipSettings{});  // and its mip chain
    asset.textures.erase("_BumpMap");
    JAGE_CHECK(rn::impostor_surface(asset, load, s, issues, error, load_import) && s.base_sampler == clamped && s.detail_albedo_sampler == clamped && s.metallic_gloss_sampler == a::SamplerSettings{});
    asset.textures["_BumpMap"] = "textures/missing.png";
    // particles, terrain and water are refused with their reason
    asset.textures.erase("_BumpMap");
    asset.shader = "ParticlesLit";
    JAGE_CHECK(!rn::impostor_surface(asset, load, s, issues, error) && error.find("particle shader") != std::string::npos);
    asset.shader = "TerrainLit";
    JAGE_CHECK(!rn::impostor_surface(asset, load, s, issues, error) && error.find("terrain shader") != std::string::npos);
    asset.shader = std::string(rn::kJageWater);
    JAGE_CHECK(!rn::impostor_surface(asset, load, s, issues, error) && error.find("without an impostor model") != std::string::npos);
}

// A map's import settings reach the bake's loader as they reach the mesh's: its mip chain and largest size, each a source of the bake.
JAGE_TEST(impostor, a_bake_asks_for_the_mips_its_maps_were_imported_with) {
    const jage::test::TempDir dir_tmp("impostor-map-mips", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir_tmp.path(), "ImpostorMapMips", error));
    a::Image leaf;
    leaf.width = leaf.height = 4; leaf.pixels.assign(64, 200);
    JAGE_CHECK(p::create_directories(p::join(dir_tmp.path(), "assets/textures")) && p::write_file(p::join(dir_tmp.path(), "assets/textures/leaf.png"), a::encode_png(leaf)));
    const auto read = [&](const char* settings) {
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(settings, v, perr));
        {
            a::Database set(dir_tmp.path());
            JAGE_CHECK(set.open());
            set.scan();
            if (const a::ManifestEntry* e = set.manifest().find_path("textures/leaf.png")) if (a::ManifestEntry* m = set.manifest().find(e->id)) m->settings = std::move(v);
            JAGE_CHECK(set.save() && set.save_manifest());
        }
        a::Database db(dir_tmp.path());
        JAGE_CHECK(db.open());
        rn::MaterialTextureImport imp;
        jage::core::Sha256Stream sources;
        JAGE_CHECK(rn::bake_import_loader(db, sources)("textures/leaf.png", imp));
        const jage::core::Sha256 key = sources.finish();
        rn::MaterialAsset asset;
        asset.shader = "Lit";
        asset.textures["_BaseMap"] = "textures/leaf.png";
        a::ImpostorSurface surface;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::impostor_surface(asset, rn::bake_texture_loader(db), surface, issues, error, rn::bake_import_loader(db, sources)));
        return std::tuple{imp, key, surface.base_map.width};
    };
    const auto [plain, plain_key, plain_width] = read("{}");
    const auto [leafy, leafy_key, leafy_width] = read(R"({"alpha_is_transparency": true, "mip_preserve_coverage": true, "alpha_cutoff": 0.4, "max_size": 2})");
    JAGE_CHECK(plain.mips == a::MipSettings{} && leafy.mips.alpha_transparency && leafy.mips.preserve_coverage && leafy.mips.alpha_cutoff == 0.4f && leafy.max_size == 2);
    JAGE_CHECK(!(plain_key == leafy_key) && plain_width == 4 && leafy_width == 2);
}

// The bake's key takes an external image of a model by its own hash, so editing the image re-bakes; a cached entry that does not read
// bakes from the decoded maps (inside the derivation's producer), never from the key pass's placeholders
JAGE_TEST(impostor, a_model_images_edit_changes_the_key_and_an_unreadable_entry_bakes_from_decoded_maps) {
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir_tmp_3("impostor-model-key", false);
    const std::string& dir = dir_tmp_3.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorModelKey", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    std::string mesh_id, material_id;
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sa : r.subassets) {
        if (sa.name == "mesh:Cube") mesh_id = sa.id.str();
        if (sa.name == "material:CrateMaterial") material_id = sa.id.str();
    }
    JAGE_CHECK(!mesh_id.empty() && !material_id.empty());
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    jage::scene::Entity& e = doc.create("Crate", {});
    jage::core::json::Value mr, imp;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + material_id + "\" }", mr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    e.components["MeshRenderer"] = mr;
    e.components["Impostor"] = imp;
    auto bake = [&](std::vector<rn::ProjectImpostor>& out) { out.clear(); error.clear(); return rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", out, error) && out.size() == 1; };
    std::vector<rn::ProjectImpostor> first, again, edited;
    JAGE_CHECK(bake(first));
    if (first.size() != 1) { jage::jobs::stop(); return; }
    // a wood of one tree derives it once, however many entities stand in it: the fraction is no input of the bake
    jage::scene::Document wood;
    for (int i = 0; i < 3; ++i) {
        jage::scene::Entity& tree = wood.create("Tree " + std::to_string(i), {});
        tree.components["MeshRenderer"] = mr;
        tree.components["Impostor"] = imp;
    }
    std::vector<rn::ProjectImpostor> once;
    JAGE_CHECK(rn::derive_project_impostors(project, db, wood, rn::RenderSettings{}, "desktop", once, error));
    std::printf("    a wood of 3 equal trees: %zu impostors derived\n", once.size());
    JAGE_CHECK(once.size() == 1 && once[0].repeats == std::vector<std::string>({"Tree 1", "Tree 2"}) && once[0].key == first[0].key);
    const std::string entry = db.derivations().path_of(first[0].packed_derivation);
    std::vector<std::uint8_t> whole;
    JAGE_CHECK(p::read_file(entry, whole) && whole.size() > 64);
    // an entry that reads but is cut short is a miss too: baked again from the decoded maps and written anew
    JAGE_CHECK(p::write_file(entry, std::span<const std::uint8_t>(whole.data(), whole.size() / 2)));
    std::vector<rn::ProjectImpostor> cut;
    JAGE_CHECK(bake(cut));
    if (cut.size() == 1) JAGE_CHECK(cut[0].baked && cut[0].blob.albedo == first[0].blob.albedo);
    std::vector<std::uint8_t> rewritten;
    JAGE_CHECK(p::read_file(entry, rewritten) && rewritten == whole);
    // the entry exists and does not read (a directory under its name; the cache keeps this run in memory after): the producer runs and decodes the maps
    JAGE_CHECK(p::remove_file(entry) && p::create_directories(entry));
    JAGE_CHECK(bake(again) && again[0].derivation == first[0].derivation);
    (void)p::remove_directory(entry);
    if (again.size() == 1) JAGE_CHECK(again[0].baked && again[0].blob.albedo == first[0].blob.albedo);
    // an edit of the external image changes the key
    a::Image crate;
    std::vector<std::uint8_t> png;
    JAGE_CHECK(p::read_file(p::join(models, "crate_albedo.png"), png) && a::decode_image(png, crate, error));
    for (std::size_t i = 0; i < crate.pixels.size(); i += 4) crate.pixels[i] = static_cast<std::uint8_t>(255 - crate.pixels[i]);
    JAGE_CHECK(p::write_file(p::join(models, "crate_albedo.png"), a::encode_png(crate)));
    JAGE_CHECK(bake(edited));
    if (edited.size() == 1) JAGE_CHECK(edited[0].derivation != first[0].derivation && edited[0].packed_derivation != first[0].packed_derivation && edited[0].baked && edited[0].blob.albedo != first[0].blob.albedo);
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

// A loose project's bind whose impostor is cached decodes no model image, a JPEG one included (the key hashes its bytes)
JAGE_TEST(impostor, a_cached_bake_over_a_jpeg_model_image_decodes_nothing) {
    if (!jage::jobs::started()) jage::jobs::start();
    const jage::test::TempDir dir_tmp_4("impostor-model-jpeg", false);
    const std::string& dir = dir_tmp_4.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorModelJpeg", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models));
    for (const char* f : {"scene.gltf", "scene.bin"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    std::string gltf;
    JAGE_CHECK(p::read_text(p::join(models, "scene.gltf"), gltf) && gltf.find("crate_albedo.png") != std::string::npos);
    gltf.replace(gltf.find("crate_albedo.png"), 16, "crate_albedo.jpg");
    JAGE_CHECK(p::write_text(p::join(models, "scene.gltf"), gltf));
    std::vector<std::uint8_t> png;
    a::Image crate;
    JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/crate_albedo.png", png) && a::decode_image(png, crate, error));
    JAGE_CHECK(p::write_file(p::join(models, "crate_albedo.jpg"), a::encode_jpeg(crate)));
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    std::string mesh_id, material_id;
    for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sa : r.subassets) {
        if (sa.name == "mesh:Cube") mesh_id = sa.id.str();
        if (sa.name == "material:CrateMaterial") material_id = sa.id.str();
    }
    JAGE_CHECK(!mesh_id.empty() && !material_id.empty());
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    jage::scene::Entity& e = doc.create("Crate", {});
    jage::core::json::Value mr, imp;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + material_id + "\" }", mr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    e.components["MeshRenderer"] = mr;
    e.components["Impostor"] = imp;
    std::vector<rn::ProjectImpostor> first, cached;
    JAGE_CHECK(rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", first, error) && first.size() == 1 && first[0].baked);
    const std::uint64_t decoded = a::images_decoded();
    JAGE_CHECK(rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", cached, error) && cached.size() == 1 && !cached[0].baked);
    std::printf("    a cached bind over the JPEG model image decoded %llu images\n", static_cast<unsigned long long>(a::images_decoded() - decoded));
    JAGE_CHECK(a::images_decoded() == decoded);
    jage::jobs::stop();
    (void)p::remove_directory(dir);
}

// `jage impostor bake | inspect` on a project: a miss bakes, a hit reads the cache, a profile changes the derivation
JAGE_TEST(impostorcli, bake_and_inspect_a_project_scene) {
    const jage::test::TempDir dir_tmp_1("impostor-cli", false);
    const std::string& dir = dir_tmp_1.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorCli", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    rn::MaterialAsset crate;
    crate.name = "crate";
    crate.shader = "Lit";
    crate.textures["_BaseMap"] = "models/crate_albedo.png";
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/crate.material.json"), jage::core::json::write(crate.to_json()) + "\n"));
    std::string mesh_id, material_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& s : r.subassets) if (s.name == "mesh:Cube") mesh_id = s.id.str();
            if (r.path == "materials/crate.material.json") material_id = r.id.str();
        }
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    JAGE_CHECK(!mesh_id.empty() && !material_id.empty());
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    jage::scene::Entity& e = doc.create("Crate", {});
    jage::core::json::Value tr, mr, imp;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 0.5, -30], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr));
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + material_id + "\" }", mr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    e.components["Transform"] = tr;
    e.components["MeshRenderer"] = mr;
    e.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());
    p::ProcessResult res;
    const std::string report = p::join(dir, "report.json");
    auto read_report = [&](jage::core::json::Value& out) { std::string text; return p::read_text(report, text) && jage::core::json::parse(text, out, perr) && out.type() == jage::core::json::Type::Array && out.as_array().size() == 1; };
    const std::string_view bake[] = {"impostor", "bake", dir, "main", "--report", report};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
    jage::core::json::Value first, second;
    JAGE_CHECK(read_report(first));
    const jage::core::json::Value& f = first.as_array()[0];
    JAGE_CHECK(f.find("name")->as_string() == "Crate" && f.find("baked")->as_bool() && f.find("atlas_size")->as_double() == 128 && f.find("covered_texels")->as_double() > 0);
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && read_report(second));
    JAGE_CHECK(!second.as_array()[0].find("baked")->as_bool() && second.as_array()[0].find("sha256")->as_string() == f.find("sha256")->as_string());
    JAGE_CHECK(res.stdout_text.find("from the cache") != std::string::npos);
    // the albedo's sampler state is a source: Point and Clamp in its import settings bake anew with other bytes
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        const a::ManifestEntry* found = db.manifest().find_path("models/crate_albedo.png");
        JAGE_CHECK(found != nullptr);
        if (found != nullptr) {
            a::ManifestEntry* entry = db.manifest().find(found->id);
            a::SamplerSettings point;
            point.filter = a::TextureFilter::Point;
            point.wrap_u = point.wrap_v = a::TextureWrap::Clamp;
            jage::core::json::Object o = entry->settings.type() == jage::core::json::Type::Object ? entry->settings.as_object() : jage::core::json::Object{};
            a::write_sampler_settings(point, o);
            entry->settings = jage::core::json::Value(std::move(o));
            db.manifest().touch(entry->id);
        }
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    jage::core::json::Value third;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res) && read_report(third));
    JAGE_CHECK(third.as_array()[0].find("baked")->as_bool() && third.as_array()[0].find("sha256")->as_string() != f.find("sha256")->as_string());
    // inspect: the three atlases and the metadata
    const std::string out = p::join(dir, "inspect");
    const std::string_view inspect[] = {"impostor", "inspect", dir, "main", "--out", out, "--entity", "Crate"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, inspect, res));
    std::vector<std::uint8_t> png;
    a::Image img;
    JAGE_CHECK(p::read_file(p::join(out, "Crate.albedo.png"), png) && a::decode_image(png, img, error) && img.width == 128);
    JAGE_CHECK(p::exists(p::join(out, "Crate.normal.png")) && p::exists(p::join(out, "Crate.surface.png")) && p::exists(p::join(out, "Crate.json")));
    // the component's frames win over the profile's; with frames 0 the low profile's 8 x 64 apply
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 0, "frame_size": 0 })", imp, perr));
    jage::scene::Document doc2;
    JAGE_CHECK(doc2.load(scene_dir(project, "main"), issues));
    const jage::scene::Entity* named = doc2.find_name("Crate");
    JAGE_CHECK(named != nullptr);
    if (named != nullptr) doc2.find(named->id)->components["Impostor"] = imp;
    JAGE_CHECK(doc2.save());
    const std::string_view bake_low[] = {"impostor", "bake", dir, "main", "--profile", "low", "--report", report};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake_low, res) && read_report(first));
    JAGE_CHECK(first.as_array()[0].find("frames")->as_double() == 8 && first.as_array()[0].find("atlas_size")->as_double() == 512);
    // the encoding: three BC7 atlases under a third of the RGBA8 atlases with their mips (the report names formats and bytes)
    JAGE_CHECK(first.as_array()[0].find("gpu_bytes")->as_double() * 3 < first.as_array()[0].find("rgba8_bytes")->as_double() && first.as_array()[0].find("textures")->find("albedo")->find("format")->as_string() == "bc7-srgb");
    // the procedural tree without a project
    const std::string_view tree[] = {"impostor", "bake", "test-tree", "--frames", "6", "--frame-size", "32", "--report", report};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, tree, res) && read_report(first) && first.as_array()[0].find("atlas_size")->as_double() == 192);
    const std::string_view wrong[] = {"impostor", "bake", "test-tree", "--frame-size", "48"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, wrong, res, 1) && res.stdout_text.find("power of two") != std::string::npos);
    if (jage::test::try_create_native_device("impostor-tests", true) != nullptr) {
        // the project renders with its impostor bound (no missing asset, the impostor drawn)
        const std::string frame = p::join(dir, "frame.png");
        const std::string_view render[] = {"render", dir, "main", "--out", frame, "--size", "64x36"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, res) && res.stdout_text.find("missing") == std::string::npos && p::exists(frame));
    }
    (void)p::remove_directory(dir);
}

// Bug: a MeshRenderer naming a model's material: sub-asset did not bake ("material asset missing"); it bakes with the model's values and maps.
JAGE_TEST(impostorcli, a_model_material_bakes_with_its_own_values_and_maps) {
    const jage::test::TempDir dir_tmp_2("impostor-model-material", false);
    const std::string& dir = dir_tmp_2.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorModelMaterial", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    std::string mesh_id, material_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& s : r.subassets) {
            if (s.name == "mesh:Cube") mesh_id = s.id.str();
            if (s.name == "material:CrateMaterial") material_id = s.id.str();
        }
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    JAGE_CHECK(!mesh_id.empty() && !material_id.empty());
    const std::string report = p::join(dir, "report.json");
    // the same cube baked with the model's material and with the default one: two bakes, two results
    std::string sha[2];
    for (int k = 0; k < 2; ++k) {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        JAGE_CHECK(doc.load(p::join(dir, "scenes/main"), issues));
        const jage::scene::Entity* old = doc.find_name("Crate");
        jage::scene::Entity& e = old != nullptr ? *doc.find(old->id) : doc.create("Crate", {});
        jage::core::json::Value tr, mr, imp;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 0.5, -30], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr));
        JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\"" + (k == 0 ? ", \"material\": \"" + material_id + "\"" : std::string()) + " }", mr, perr));
        JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
        e.components["Transform"] = tr;
        e.components["MeshRenderer"] = mr;
        e.components["Impostor"] = imp;
        JAGE_CHECK(doc.save(p::join(dir, "scenes/main"), issues));
        p::ProcessResult res;
        const std::string_view bake[] = {"impostor", "bake", dir, "main", "--report", report};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake, res));
        JAGE_CHECK(res.stdout_text.find("missing") == std::string::npos);
        std::string text;
        jage::core::json::Value v;
        JAGE_CHECK(p::read_text(report, text) && jage::core::json::parse(text, v, perr) && v.type() == jage::core::json::Type::Array && v.as_array().size() == 1);
        if (v.type() != jage::core::json::Type::Array || v.as_array().size() != 1) return;
        const jage::core::json::Value& f = v.as_array()[0];
        JAGE_CHECK(f.find("baked") != nullptr && f.find("baked")->as_bool() && f.find("covered_texels")->as_double() > 0);
        sha[k] = f.find("sha256") != nullptr ? f.find("sha256")->as_string() : std::string();
    }
    JAGE_CHECK(!sha[0].empty() && sha[0] != sha[1]);
    (void)p::remove_directory(dir);
}

JAGE_TEST(impostorcli, a_material_texture_referenced_by_asset_id_bakes_and_hashes_into_the_key) {
    const jage::test::TempDir dir_tmp("impostor-assetid-tex", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorAssetId", error));
    const std::string models = p::join(dir, "assets/models");
    const std::string textures = p::join(dir, "assets/textures");
    JAGE_CHECK(p::create_directories(models) && p::create_directories(textures) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    auto write_solid_png = [&](const std::string& path, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        a::Image img;
        img.width = img.height = 16;
        img.pixels.resize(16u * 16u * 4u);
        for (std::size_t i = 0; i < 256u; ++i) {
            img.pixels[i * 4u] = r; img.pixels[i * 4u + 1u] = g; img.pixels[i * 4u + 2u] = b; img.pixels[i * 4u + 3u] = 255;
        }
        return p::write_file(path, a::encode_png(img));
    };
    const std::string tex_path = p::join(textures, "leaf.png");
    JAGE_CHECK(write_solid_png(tex_path, 20, 190, 35));
    std::string mesh_id, tex_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh_id = sub.id.str();
            if (r.path == "textures/leaf.png") tex_id = r.id.str();
        }
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    JAGE_CHECK(!mesh_id.empty() && tex_id.size() == 16);
    rn::MaterialAsset mat;
    mat.name = "leaf";
    mat.shader = "Lit";
    mat.textures["_BaseMap"] = tex_id;
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/leaf.material.json"), jage::core::json::write(mat.to_json()) + "\n"));
    std::string material_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) if (r.path == "materials/leaf.material.json") material_id = r.id.str();
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    JAGE_CHECK(!material_id.empty());
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    jage::scene::Entity& e = doc.create("LeafCube", {});
    jage::core::json::Value tr, mr, imp;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 0.5, -30], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr));
    JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + material_id + "\" }", mr, perr));
    JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    e.components["Transform"] = tr;
    e.components["MeshRenderer"] = mr;
    e.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());

    const std::string out1 = p::join(dir, "inspect1");
    const std::string rep1 = p::join(dir, "rep1.json");
    const std::string rep2 = p::join(dir, "rep2.json");
    p::ProcessResult res;
    const std::string_view inspect_cmd[] = {"impostor", "inspect", dir, "main", "--out", out1, "--entity", "LeafCube", "--report", rep1};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, inspect_cmd, res));
    std::vector<std::uint8_t> png;
    a::Image albedo;
    JAGE_CHECK(p::read_file(p::join(out1, "LeafCube.albedo.png"), png) && a::decode_image(png, albedo, error));
    std::uint64_t cov = 0, sum_r = 0, sum_g = 0, sum_b = 0;
    for (std::size_t i = 0; i + 3 < albedo.pixels.size(); i += 4) {
        if (albedo.pixels[i + 3] < 128) continue;
        ++cov; sum_r += albedo.pixels[i]; sum_g += albedo.pixels[i + 1]; sum_b += albedo.pixels[i + 2];
    }
    JAGE_CHECK(cov > 100 && sum_g > sum_r * 3 && sum_g > sum_b * 3);

    const std::string rep_b1 = p::join(dir, "rep_bake1.json");
    const std::string_view bake_cmd1[] = {"impostor", "bake", dir, "main", "--entity", "LeafCube", "--report", rep_b1};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake_cmd1, res));
    JAGE_CHECK(write_solid_png(tex_path, 195, 25, 30));
    const std::string_view bake_cmd2[] = {"impostor", "bake", dir, "main", "--entity", "LeafCube", "--report", rep2};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bake_cmd2, res));
    std::string t1, t2;
    jage::core::json::Value v1, v2;
    JAGE_CHECK(p::read_text(rep_b1, t1) && p::read_text(rep2, t2) && jage::core::json::parse(t1, v1, perr) && jage::core::json::parse(t2, v2, perr));
    const jage::core::json::Value& b1 = v1.as_array()[0];
    const jage::core::json::Value& b2 = v2.as_array()[0];
    JAGE_CHECK(b1.find("derivation") != nullptr && b2.find("derivation") != nullptr &&
               b1.find("derivation")->as_string() != b2.find("derivation")->as_string());
    JAGE_CHECK(b1.find("sha256") != nullptr && b2.find("sha256") != nullptr &&
               b1.find("sha256")->as_string() != b2.find("sha256")->as_string());
    (void)p::remove_directory(dir);
}

JAGE_TEST(impostorgpu, the_scene_draws_impostors_with_shadows_and_matches_its_reference) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::impostor_scene_settings();
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    JAGE_CHECK(is.blob.atlas_size == 1536);
    std::vector<std::uint8_t> img, again, ref;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    const rn::RenderStats st = renderer.stats();
    std::printf("    %u on their impostor, %u impostor draws, %u impostor shadow draws, %u cross-fading, bake %.1f ms\n", st.impostors, st.impostor_draws, st.impostor_shadow_draws, st.lod_fading, is.bake_ms);
    JAGE_CHECK(st.impostors >= 6 && st.impostor_draws >= 1 && st.impostor_shadow_draws >= 1 && st.lod_fading >= 1);
    // the impostor level is the one after the mesh's LODs, in the histogram
    JAGE_CHECK(st.lod_histogram.size() == 2 && st.lod_histogram[1] >= 6);
    // every impostor bucket draws the quad with the impostor's material and its own variant
    // reduced in the low profile (the GL classes), whose frames take Lit's reduced forms
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == rn::Renderer::kImpostorProgram) JAGE_CHECK(b.mesh == renderer.impostor_mesh() && b.material == is.impostor && (b.variant & rn::kLitSpecialised) != 0 && (b.variant & rn::kImpostorBlend) != 0 && (b.variant & rn::kImpostorParallax) != 0 && ((b.variant & rn::kLitReduced) != 0) == renderer.low_profile());
    // a fading tree is drawn twice: its mesh with the visible share, its impostor with the complement, in a fade bucket
    {
        bool impostor_negative = false, mesh_positive = false, fade_variant = false;
        for (const rn::Bucket& b : renderer.buckets()) {
            for (std::uint32_t k = 0; k < b.instance_count; ++k) {
                const rn::GpuInstance gi = renderer.drawn_record(b, k);
                if (b.program == rn::Renderer::kImpostorProgram && gi.lod_fade < 0) { impostor_negative = true; fade_variant = fade_variant || (b.variant & rn::kLitLodFade) != 0; }
                if (b.program == 0 && b.mesh == is.mesh_tree && gi.lod_fade > 0) mesh_positive = true;
            }
        }
        JAGE_CHECK(impostor_negative && mesh_positive && fade_variant);
    }
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == img);  // deterministic
    // the reference: the Metal image exactly; another backend within the stated difference
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/impostors.rgba";
    if (renderer.low_profile()) std::printf("    skipped: impostors.rgba holds the desktop profile, this renderer draws the low profile's reduced forms\n");
    else if (jage::test::load_reference(ref_file, img, ref, sh.device->capabilities().backend == jage::rhi::Backend::Metal)) {
        const bool matches = rn::impostor_scene_matches_reference(img, ref, sh.device->capabilities().backend);
        if (!matches) jage::test::keep_actual(ref_file, img);
        JAGE_CHECK(matches);
    }
    // the profile's impostor_cross_fade off: the band switches to the impostor (no pair drawn)
    settings.impostor_cross_fade = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && renderer.stats().lod_fading == 0 && again != img);
    settings.impostor_cross_fade = true;
    // impostors off: the last mesh LOD draws in their place
    settings.impostors = false;
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && renderer.stats().impostors == 0 && renderer.stats().impostor_shadow_draws == 0 && again != img);
    JAGE_CHECK(renderer.stats().lod_histogram.size() == 1);
    settings.impostors = true;
    // Animate Cross-fading: moving a tree beyond the impostor's fraction fades over the duration, then settles
    for (const jage::ecs::Entity t : is.trees) { rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(t); mr->lod_fade_width = 0; mr->lod_fade_animate = true; }
    world.advance_tick();
    settings.time_seconds = 0;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().lod_fading == 0);
    world.get<jage::scene::Transform>(is.trees[0])->position.z = -40;  // the near tree goes far: mesh to impostor
    world.advance_tick();
    settings.time_seconds = 0.2;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().lod_fading == 1);
    settings.time_seconds = 0.8;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().lod_fading == 0);
    // levels that come late move the impostor's index: one at rest stays, without a fade
    constexpr std::uint64_t kLateMesh = 0x17EE;
    a::MeshBlob late = a::full_level(rn::make_sphere(1.0f, 24, 12));
    renderer.bind_mesh(kLateMesh, renderer.meshes().add("impostor-late-levels", late));
    for (const jage::ecs::Entity t : is.trees) {
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(t);
        mr->mesh.id = kLateMesh;
        renderer.bind_impostor(rn::impostor_key(kLateMesh, mr->material.id, *world.get<rn::Impostor>(t)), is.impostor);
    }
    world.advance_tick();
    for (const double at : {2.0, 3.0}) { settings.time_seconds = at; JAGE_CHECK(renderer.render_to_image(world, settings, img, error)); }
    const std::uint32_t resting = renderer.stats().impostors;
    JAGE_CHECK(resting >= 6 && renderer.stats().lod_fading == 0);
    for (const float fraction : {0.2f, 0.1f}) { late.lods.push_back(late.lods.front()); late.lods.back().screen_fraction = fraction; }
    JAGE_CHECK(renderer.meshes().add_levels(renderer.bound_mesh(kLateMesh), rn::MeshStore::prepare(late, 1)));
    settings.time_seconds = 3.1;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    std::printf("    levels come late: %u of %u stay on their impostor, %u fade\n", renderer.stats().impostors, resting, renderer.stats().lod_fading);
    JAGE_CHECK(renderer.stats().impostors == resting && renderer.stats().lod_fading == 0);
}

// Bug: the vertex stage handed the masks on as float bits, and a renderer on every layer sent a NaN; Metal's shader validation reports it.
JAGE_TEST(impostorgpu, a_tree_on_every_rendering_layer_draws_as_on_the_first) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    const rn::RenderSettings settings = rn::impostor_scene_settings();
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    std::vector<std::uint8_t> first, every;
    JAGE_CHECK(renderer.render_to_image(world, settings, first, error) && renderer.stats().impostor_draws >= 1);
    for (const jage::ecs::Entity t : is.trees) world.get<rn::MeshRenderer>(t)->layers = 0xFFFFFFFFu;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, every, error) && every == first);
}

// One bake per layout; every view is a world of its own with the camera at its eye, and each draws with the blend on and off.
JAGE_TEST(impostorgpu, each_view_shows_its_frame) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorSettings bake;
    bake.frames = 9;
    bake.frame_size = 64;
    for (const a::ImpostorLayout layout : {a::ImpostorLayout::Hemisphere, a::ImpostorLayout::Sphere}) {
        bake.layout = layout;
        // looking from +X, +Z, -X, above and (sphere) below: the face towards the camera dominates the centre
        struct View { jage::schema::Vec3 eye; int rgb[3]; bool below; };
        const View views[] = {{{12, 0.2f, 0}, {1, 0, 0}, false}, {{0, 0.2f, 12}, {0, 0, 1}, false}, {{-12, 0.2f, 0.01f}, {0, 1, 1}, false}, {{0.01f, 12, 0}, {0, 1, 0}, false}, {{0.01f, -12, 0}, {1, 0, 1}, true}};
        for (const View& v : views) {
            if (v.below && layout == a::ImpostorLayout::Hemisphere) continue;
            for (const bool blend : {true, false}) {
                std::string error;
                jage::ecs::World world;
                Single s;
                JAGE_CHECK(build_single(renderer, world, s, layout == a::ImpostorLayout::Hemisphere ? "cube-hemisphere" : "cube-sphere", coloured_cube(), bake, v.eye, {0, 0, 0}, 1.0f, error));
                rn::RenderSettings settings = rn::test_scene_settings();
                settings.width = settings.height = 64;
                settings.impostor_blend = blend;
                std::vector<std::uint8_t> img;
                JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostors == 1);
                const std::uint8_t* c = &img[(32 * 64 + 32) * 4];
                // the face's channels lit, the others below 40 percent of the brightest
                const int top = std::max({c[0], c[1], c[2]});
                bool match = top > 60;
                for (int k = 0; k < 3; ++k) match = match && (v.rgb[k] != 0 ? c[k] > 60 : c[k] * 10 < top * 4);
                JAGE_CHECK(match);
                if (!match) std::printf("    layout %d blend %d eye (%g %g %g): %u %u %u\n", static_cast<int>(layout), blend ? 1 : 0, static_cast<double>(v.eye.x), static_cast<double>(v.eye.y), static_cast<double>(v.eye.z), c[0], c[1], c[2]);
            }
        }
    }
}

// The mean difference of two pictures over the box of both silhouettes.
double box_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint32_t size) {
    std::uint32_t x0 = size, y0 = size, x1 = 0, y1 = 0;
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const std::size_t o = (static_cast<std::size_t>(y) * size + x) * 4;
        if (a[o] + a[o + 1] + a[o + 2] > 6 || b[o] + b[o + 1] + b[o + 2] > 6) { x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y); }
    }
    double sum = 0;
    std::size_t n = 0;
    for (std::uint32_t y = y0; y <= y1 && x0 <= x1; ++y) for (std::uint32_t x = x0; x <= x1; ++x) {
        const std::size_t o = (static_cast<std::size_t>(y) * size + x) * 4;
        for (std::size_t c = 0; c < 3; ++c) sum += std::abs(static_cast<int>(a[o + c]) - static_cast<int>(b[o + c]));
        n += 3;
    }
    return n > 0 ? sum / static_cast<double>(n) : 255.0;
}

// The mesh's own difference when the camera moves by half a texel of the atlas to either side: what the measure says of a perfect impostor.
double half_texel_difference(rn::Renderer& renderer, jage::ecs::World& world, jage::ecs::Entity camera, const rn::RenderSettings& settings, const std::vector<std::uint8_t>& mesh, float half) {
    jage::scene::Transform& t = *world.get<jage::scene::Transform>(camera);
    const jage::schema::Vec3 at = t.position;
    const jage::schema::Quat q = t.rotation;
    const jage::schema::Vec3 right{1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y + q.w * q.z), 2 * (q.x * q.z - q.w * q.y)};
    double sum = 0;
    for (const float side : {-half, half}) {
        world.get<jage::scene::Transform>(camera)->position = {at.x + right.x * side, at.y + right.y * side, at.z + right.z * side};
        world.advance_tick();
        std::vector<std::uint8_t> moved;
        std::string error;
        JAGE_CHECK(renderer.render_to_image(world, settings, moved, error) && renderer.stats().impostors == 0);
        sum += box_difference(moved, mesh, settings.width) / 2;
    }
    world.get<jage::scene::Transform>(camera)->position = at;
    world.advance_tick();
    return sum;
}

// What each pixel of the mesh holds: the mesh drawn at four times the size, averaged in linear light.
std::vector<std::uint8_t> averaged_mesh(rn::Renderer& renderer, jage::ecs::World& world, rn::RenderSettings settings) {
    const std::uint32_t size = settings.width;
    settings.width = settings.height = size * 4;
    std::vector<std::uint8_t> big, out(static_cast<std::size_t>(size) * size * 4, 255);
    std::string error;
    JAGE_CHECK(renderer.render_to_image(world, settings, big, error) && renderer.stats().impostors == 0);
    if (big.size() != out.size() * 16) return out;
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) for (std::size_t c = 0; c < 3; ++c) {
        double sum = 0;
        for (std::uint32_t k = 0; k < 16; ++k) {
            const double v = big[((static_cast<std::size_t>(y) * 4 + k / 4) * size * 4 + static_cast<std::size_t>(x) * 4 + k % 4) * 4 + c] / 255.0;
            sum += (v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4)) / 16;
        }
        out[(static_cast<std::size_t>(y) * size + x) * 4 + c] = static_cast<std::uint8_t>(std::lround(255 * (sum <= 0.0031308 ? sum * 12.92 : 1.055 * std::pow(sum, 1 / 2.4) - 0.055)));
    }
    return out;
}
double mean_level(const std::vector<std::uint8_t>& im) { double sum = 0; std::size_t n = 0; for (std::size_t i = 0; i + 3 < im.size(); i += 4) if (const int v = im[i] + im[i + 1] + im[i + 2]; v > 6) { sum += v; n += 3; } return n > 0 ? sum / static_cast<double>(n) : 0; }

// Impostor vs mesh at distance: coverage within 10 percent (low-profile forms: 12), its colour within 11 levels of the averaged mesh (13.5), its light within 4 percent of the mesh's.
JAGE_TEST(impostorgpu, the_impostor_matches_its_mesh_at_distance) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart tree = rn::make_impostor_tree();
    struct Case { const char* name; std::uint32_t frames, frame_size; bool blend, parallax; double coverage, mean; };
    const Case cases[] = {{"desktop", 12, 128, true, true, 0.10, 11}, {"low", 8, 64, false, false, 0.12, 13.5}};
    for (const Case& cs : cases) for (const float yaw : {0.0f, 50.0f, 125.0f}) {
        a::ImpostorSettings bake;
        bake.frames = cs.frames;
        bake.frame_size = cs.frame_size;
        const float rad = yaw * 0.01745329f;
        const jage::schema::Vec3 eye{std::sin(rad) * 13.0f, 2.5f, std::cos(rad) * 13.0f};
        std::string error;
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, eye, {0, 1.2f, 0}, 1.0f, error));
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 128;
        settings.impostor_blend = cs.blend;
        settings.impostor_parallax = cs.parallax;
        settings.impostor_march_steps = cs.parallax ? 12u : 0u;
        std::vector<std::uint8_t> imp, mesh;
        JAGE_CHECK(renderer.render_to_image(world, settings, imp, error) && renderer.stats().impostors == 1);
        settings.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, settings, mesh, error) && renderer.stats().impostors == 0);
        const std::size_t ci = covered(imp), cm = covered(mesh);
        const Baked* baked = bake_once("tree", tree, bake, error);
        const double mean = box_difference(imp, mesh, 128), moved = baked != nullptr ? half_texel_difference(renderer, world, s.camera, settings, mesh, baked->blob.radius / static_cast<float>(bake.frame_size)) : 0;
        const double coverage = cm > 0 ? std::fabs(static_cast<double>(ci) - static_cast<double>(cm)) / static_cast<double>(cm) : 1.0;
        const std::vector<std::uint8_t> whole = averaged_mesh(renderer, world, settings);
        std::printf("    %s yaw %g: coverage %zu vs %zu pixels (%.1f %%), mean difference %.2f over the box, the mesh moved by half a texel %.2f\n", cs.name, static_cast<double>(yaw), ci, cm, coverage * 100.0, mean, moved);
        const double own = box_difference(imp, whole, 128), light = mean_level(imp) / mean_level(mesh) - 1;
        std::printf("      against the averaged mesh: impostor %.2f, mesh %.2f; mean level %.1f, the mesh's %.1f (%.1f %%)\n", own, box_difference(mesh, whole, 128), mean_level(imp), mean_level(mesh), light * 100);
        JAGE_CHECK(cm > 300 && coverage <= cs.coverage && own <= cs.mean && std::fabs(light) <= 0.04);
    }
    // shadows: the tree on a ground plane under the sun, its shadow texels from the impostor against the mesh's
    {
        std::string error;
        jage::ecs::World world;
        Single s;
        a::ImpostorSettings bake;
        JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, {0, 3, 18}, {0, 1.2f, 0}, 1.0f, error));
        world.get<rn::Light>(s.sun)->shadows = true;
        world.advance_tick();
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 64;
        settings.shadow_levels = 1;
        settings.shadow_distance = 40;
        std::vector<std::uint8_t> img;
        std::vector<float> atlas;
        std::uint32_t size = 0;
        auto shadow_texels = [&]() { std::size_t n = 0; for (const float d : atlas) if (d < 1.0f) ++n; return n; };
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostor_shadow_draws == 1 && renderer.read_shadow_atlas(atlas, size));
        const std::size_t from_impostor = shadow_texels();
        settings.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.read_shadow_atlas(atlas, size));
        const std::size_t from_mesh = shadow_texels();
        std::printf("    shadow texels: impostor %zu, mesh %zu\n", from_impostor, from_mesh);
        JAGE_CHECK(from_mesh > 100 && std::fabs(static_cast<double>(from_impostor) - static_cast<double>(from_mesh)) <= 0.2 * static_cast<double>(from_mesh));
    }
}

// Coarse mips stay inside their frame: no pixel takes a neighbour frame's colour (manual chapter 15).
JAGE_TEST(impostorgpu, coarse_mips_do_not_bleed_across_frames) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorBlob blob;
    blob.settings.frames = 2;
    blob.settings.frame_size = 16;
    blob.frame_width = blob.frame_height = 16;
    blob.atlas_width = blob.atlas_height = blob.atlas_size = 32;
    blob.radius = 1;
    blob.covered_texels = 32 * 32;
    // frames by grid point: (0, 0) -X red, (1, 0) +Z green, (0, 1) -Z blue, (1, 1) +X yellow
    const std::uint8_t colours[4][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}};
    for (std::uint32_t y = 0; y < 32; ++y) for (std::uint32_t x = 0; x < 32; ++x) {
        const std::uint8_t* c = colours[(y / 16) * 2 + x / 16];
        const std::uint8_t px[4] = {c[0], c[1], c[2], 255}, n[4] = {255, 128, 128, 255};
        for (int k = 0; k < 4; ++k) { blob.albedo.push_back(px[k]); blob.normal.push_back(n[k]); }
        blob.depth.push_back(128);
    }
    for (std::uint32_t i = 0; i < 16 * 16; ++i) {
        const std::uint8_t s[4] = {0, 128, 0, 255};
        for (int k = 0; k < 4; ++k) blob.surface.push_back(s[k]);
    }
    // the colour frames instead of the cube's bake, encoded once for the three distances
    a::ImpostorTextures colour_textures;
    std::string setup_error;
    JAGE_CHECK(a::encode_impostor_textures(blob, jage::shaders::default_profile(), colour_textures, setup_error));
    const std::uint32_t colour = renderer.add_impostor("bleed/impostor", blob, colour_textures);
    for (const float distance : {6.0f, 24.0f, 60.0f}) {
        std::string error;
        jage::ecs::World world;
        Single single;
        a::ImpostorPart cube;
        cube.mesh = rn::make_cube(1);
        a::ImpostorSettings bake;
        bake.frames = 2; bake.frame_size = 16;
        JAGE_CHECK(build_single(renderer, world, single, "bleed-cube", cube, bake, {distance, 0, 0}, {0, 0, 0}, 1.0f, error));
        rn::Impostor c;
        c.screen_fraction = 1.0f;
        renderer.bind_impostor(rn::impostor_key(single.mesh_id, single.material_id, c), colour);
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 64;
        settings.impostor_blend = false;
        settings.impostor_parallax = false;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostors == 1);
        std::size_t covered_px = 0, bleeding = 0;
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) {
            const int r = img[i], g = img[i + 1], b = img[i + 2];
            if (r + g + b <= 6) continue;
            ++covered_px;
            if (b * 4 > std::max(r, g) || std::abs(r - g) * 3 > std::max(r, g)) ++bleeding;  // yellow: red and green alike, no blue
        }
        std::printf("    from %g m: %zu pixels, %zu bleeding\n", static_cast<double>(distance), covered_px, bleeding);
        JAGE_CHECK(covered_px > 0 && bleeding == 0);
    }
}

// Spot and point shadows of an impostor come from the light's position and match its mesh's within a fifth
JAGE_TEST(impostorgpu, punctual_shadows_come_from_the_light) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart tree = rn::make_impostor_tree();
    struct Case { const char* name; rn::LightKind kind; jage::schema::Vec3 position; jage::schema::Quat rotation; };
    const Case cases[] = {{"point beside", rn::LightKind::Point, {2.2f, 1.6f, 0.6f}, {}}, {"spot above and aside", rn::LightKind::Spot, {1.8f, 4.0f, 1.0f}, rn::quat_from_euler_degrees(-60, 55, 0)}};
    for (const Case& cs : cases) {
        std::string error;
        jage::ecs::World world;
        Single s;
        a::ImpostorSettings bake;
        JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, {0, 3, 18}, {0, 1.2f, 0}, 1.0f, error));
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity light = world.create(lt);
        world.get<jage::scene::Transform>(light)->position = cs.position;
        world.get<jage::scene::Transform>(light)->rotation = cs.rotation;
        rn::Light* l = world.get<rn::Light>(light);
        l->kind = cs.kind; l->range = 12; l->spot_angle = 110; rn::set_reference_intensity(*l, 5); l->shadows = true;
        world.advance_tick();
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 64;
        settings.shadow_atlas = 4096;
        std::vector<std::uint8_t> img;
        std::vector<float> atlas;
        std::uint32_t size = 0;
        // the light's own tiles: a sun's in the cascades' atlas, a spot's or point light's in the local lights' atlas
        const bool local = cs.kind != rn::LightKind::Directional;
        auto read = [&]() { return local ? renderer.read_local_shadow_atlas(atlas, size) : renderer.read_shadow_atlas(atlas, size); };
        auto shadow_texels = [&]() {
            std::size_t n = 0;
            for (const rn::ShadowView& v : renderer.shadow_views()) {
                if ((v.kind != 0) != local) continue;
                for (std::uint32_t y = v.y; y < v.y + v.size && y < size; ++y) for (std::uint32_t x = v.x; x < v.x + v.size && x < size; ++x) if (atlas[static_cast<std::size_t>(y) * size + x] < 1.0f) ++n;
            }
            return n;
        };
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostor_shadow_draws >= 1 && read());
        const std::size_t from_impostor = shadow_texels();
        settings.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && read());
        const std::size_t from_mesh = shadow_texels();
        std::printf("    %s: shadow texels impostor %zu, mesh %zu\n", cs.name, from_impostor, from_mesh);
        JAGE_CHECK(from_mesh > 200 && std::fabs(static_cast<double>(from_impostor) - static_cast<double>(from_mesh)) <= 0.2 * static_cast<double>(from_mesh));
    }
}

// A reduced impostor shades with the main light split from the cluster's other lights (ShEvaluation::Mixed asks for the form).
JAGE_TEST(impostorgpu, a_reduced_impostor_shades_a_directional_fill_under_the_main_lights_shadow) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::impostor_scene_settings();
    settings.sun_shadow_cache = false;
    settings.sh_evaluation = rn::ShEvaluation::Mixed;
    settings.msaa = 1;
    settings.contact_shadows = rn::ContactShadowsTier::Off;
    settings.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    if (is.trees.size() < 9) { JAGE_CHECK(false); return; }
    // without the three near trees, which draw their meshes, the trees left are on their impostor
    std::vector<jage::ecs::Entity> trees(is.trees.begin() + 3, is.trees.end());
    for (std::size_t k = 0; k < 3; ++k) world.destroy(is.trees[k]);
    // the trees cast nothing, so the slab's shadow is the only one on them
    for (const jage::ecs::Entity e : trees) world.get<rn::MeshRenderer>(e)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    world.get<rn::Camera>(is.camera)->msaa = 1;
    // no ambient and no reflections: what a pixel holds is the two lights' direct light
    {
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = world.get<rn::Environment>(world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
    }
    // the sun from the camera's side, a fill beside it, a slab that only casts over the -x half
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = is.sun, fill = world.create(light_types);
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-50, 0, 0);
    world.get<jage::scene::Transform>(fill)->rotation = rn::quat_from_euler_degrees(-35, 40, 0);
    for (const jage::ecs::Entity e : {sun, fill}) { rn::Light* l = world.get<rn::Light>(e); l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 2.5f); }
    {
        const std::uint32_t cube = renderer.meshes().add_primitive("impostor-test/fill-slab", rn::make_cube(1));
        rn::GpuMaterial gm;
        gm.sampler = renderer.textures().sampler();
        const std::uint32_t material = renderer.materials().add("impostor-test/fill-slab", gm, "Lit", false, false);
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity slab = world.create(mesh_types);
        world.get<jage::scene::Transform>(slab)->position = {-30, 12, -20};
        world.get<jage::scene::Transform>(slab)->scale = {60, 0.5f, 100};
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(slab);
        mr->mesh.id = 0x2062B1; mr->material.id = 0x2062B2; mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, material);
    }
    auto frame = [&](bool sun_on, bool sun_shadows, bool fill_on, bool option) {
        const float sv = sun_on ? 1.0f : 0.0f, fv = fill_on ? 1.0f : 0.0f;
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->color = {sv, sv, sv}; sl->shadows = sun_shadows;
        rn::Light* fl = world.get<rn::Light>(fill);
        fl->color = {fv, fv, fv}; fl->shadows = false; fl->use_main_light_shadow = option;
        world.advance_tick();
        std::vector<float> out;
        JAGE_CHECK(renderer.render_to_float(world, settings, out, error));
        return out;
    };
    rn::fill_test::Frames f;
    f.dark = frame(false, true, false, false);
    f.unshadowed = frame(true, false, false, false);
    f.sun = frame(true, true, false, false);
    JAGE_CHECK(renderer.stats().impostors >= 6);
    bool reduced = false;
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == rn::Renderer::kImpostorProgram) { reduced = true; JAGE_CHECK((b.variant & rn::kLitReduced) != 0); }
    JAGE_CHECK(reduced);
    f.fill_free = frame(true, true, true, false);
    f.fill_main = frame(true, true, true, true);
    // the impostors' pixels: where the frame differs from one without the trees
    for (const jage::ecs::Entity e : trees) world.destroy(e);
    const std::vector<float> empty = frame(true, false, false, false);
    const rn::fill_test::Counts c = rn::fill_test::count(f, rn::fill_test::differing(f.unshadowed, empty));
    if (!c.holds(16)) c.print("impostors");
    JAGE_CHECK(c.holds(16));
}

// Leaves of about three texels before a bright sky: the impostor hides as much of it as its mesh where a texel is a pixel, and further away.
JAGE_TEST(impostorgpu, a_crown_lets_as_much_sky_through_as_its_mesh) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorPart leaves;
    leaves.mesh.name = "scattered-leaves";
    leaves.surface.base_color[0] = leaves.surface.base_color[1] = leaves.surface.base_color[2] = 0.0f;
    leaves.surface.smoothness = 0.0f;
    leaves.surface.double_sided = true;
    std::uint32_t seed = 12345;
    const auto next = [&seed] { seed = seed * 1103515245u + 12345u; return static_cast<float>((seed >> 8) & 255u) / 255.0f; };
    for (int row = 0; row < 40; ++row) for (int column = 0; column < 40; ++column) {
        const float x = (static_cast<float>(column) + next()) / 41.0f - 0.5f, y = (static_cast<float>(row) + next()) / 41.0f, side = 1.35f / 41.0f;
        const std::uint32_t base = static_cast<std::uint32_t>(leaves.mesh.positions.size());
        const float corners[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (const auto& c : corners) { leaves.mesh.positions.push_back({x + c[0] * side, y + c[1] * side, 0}); leaves.mesh.normals.push_back({0, 0, 1}); leaves.mesh.uv0.push_back({c[0], c[1]}); }
        for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) leaves.mesh.indices.push_back(base + i);
    }
    std::string error;
    jage::ecs::World world;
    Single s;
    a::ImpostorSettings bake;
    bake.frame_size = 128;
    JAGE_CHECK(build_single(renderer, world, s, "scattered-leaves", leaves, bake, {0, 0.5f, 5.3f}, {0, 0.5f, 0}, 1.0f, error));
    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
    rn::Environment* env = world.get<rn::Environment>(world.create(env_types));
    env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->reflection_intensity = 0.0f;
    world.get<rn::Light>(s.sun)->color = {0, 0, 0, 1};
    world.get<rn::Camera>(s.camera)->clear_color = {1, 1, 1, 1};
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = 256;
    struct Case { float distance; std::uint32_t samples; };
    for (const Case c : {Case{5.3f, 4}, Case{5.3f, 1}, Case{16.0f, 4}}) {
        world.get<jage::scene::Transform>(s.camera)->position = {0, 0.5f, c.distance};
        world.get<rn::Camera>(s.camera)->msaa = c.samples;
        const auto hidden = [&](bool impostors) {
            settings.impostors = impostors;
            world.advance_tick();
            std::vector<float> out;
            JAGE_CHECK(renderer.render_to_float(world, settings, out, error) && renderer.stats().impostors == (impostors ? 1u : 0u));
            double sum = 0;
            for (std::size_t i = 0; i + 3 < out.size(); i += 4) sum += 1.0 - static_cast<double>(out[i + 1]);
            return sum;
        };
        const double mesh = hidden(false), impostor = hidden(true);
        std::printf("    %.1f m, %u samples: the mesh hides %.1f pixels of sky, the impostor %.1f\n", static_cast<double>(c.distance), c.samples, mesh, impostor);
        JAGE_CHECK(mesh > 500 && std::fabs(impostor / mesh - 1) < 0.04);
    }
}

// A crown lit from the camera's side: its outer sides face the sun, brighter than lit from behind, the impostor's light within a tenth of its mesh's.
JAGE_TEST(impostorgpu, a_crown_shades_like_its_mesh_whichever_side_the_sun_is) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart tree = rn::make_impostor_tree();
    for (const bool reduced : {false, true}) {
        std::string error;
        jage::ecs::World world;
        Single s;
        a::ImpostorSettings bake;
        JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, {0, 2.5f, 13}, {0, 1.2f, 0}, 1.0f, error));
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity env = world.create(env_types);
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 128;
        if (reduced) settings.sh_evaluation = rn::ShEvaluation::Mixed;
        // white flat ambient alone marks the leaves; the sun alone (yaw 0: from the camera's side) lights them
        auto frame = [&](bool ambient, float yaw, bool impostors) {
            rn::Environment* e = world.get<rn::Environment>(env);
            const float av = ambient ? 1.0f : 0.0f;
            e->ambient_mode = rn::AmbientMode::Flat; e->ambient_sky_color = {av, av, av, 1}; e->ambient_intensity = 1.0f; e->reflection_intensity = 0.0f;
            const float sv = ambient ? 0.0f : 1.0f;
            world.get<rn::Light>(s.sun)->color = {sv, sv, sv, 1};
            world.get<jage::scene::Transform>(s.sun)->rotation = rn::quat_from_euler_degrees(-40, yaw, 0);
            world.advance_tick();
            settings.impostors = impostors;
            std::vector<float> out;
            JAGE_CHECK(renderer.render_to_float(world, settings, out, error) && renderer.stats().impostors == (impostors ? 1u : 0u));
            return out;
        };
        auto leaf_light = [](const std::vector<float>& mask, const std::vector<float>& lit) {
            double sum = 0;
            std::size_t n = 0;
            for (std::size_t i = 0; i * 4 + 3 < mask.size() && i * 4 + 3 < lit.size(); ++i) {
                const float r = mask[i * 4], g = mask[i * 4 + 1], b = mask[i * 4 + 2];
                if (!(g > 1.4f * r && g > 1.4f * b)) continue;
                sum += static_cast<double>(lit[i * 4] + lit[i * 4 + 1] + lit[i * 4 + 2]);
                ++n;
            }
            return n > 100 ? sum / static_cast<double>(n) : 0.0;
        };
        const std::vector<float> imask = frame(true, 0, true);
        for (const rn::Bucket& b : renderer.buckets()) if (b.program == rn::Renderer::kImpostorProgram) JAGE_CHECK(((b.variant & rn::kLitReduced) != 0) == (reduced || renderer.low_profile()));
        const std::vector<float> mmask = frame(true, 0, false);
        // each side of the sun: the leaves whose filtered normal turns away keep the light of those behind it that do not
        const auto lit_from = [&](float yaw, bool impostors) { return leaf_light(impostors ? imask : mmask, frame(false, yaw, impostors)); };
        // both sides: fifteen cards stand differently to the left and to the right
        const double imp_front = lit_from(0, true), imp_sides[2] = {lit_from(90, true), lit_from(-90, true)}, imp_back = lit_from(180, true);
        const double mesh_front = lit_from(0, false), mesh_sides[2] = {lit_from(90, false), lit_from(-90, false)}, mesh_back = lit_from(180, false);
        const double imp_side = (imp_sides[0] + imp_sides[1]) / 2, mesh_side = (mesh_sides[0] + mesh_sides[1]) / 2;
        const auto near = [&](double impostor, double mesh) { return std::fabs(impostor - mesh) <= 0.1 * mesh_front; };
        const bool holds = mesh_front > mesh_back && imp_front > imp_back && near(imp_front, mesh_front) && near(imp_side, mesh_side) && near(imp_back, mesh_back);
        std::printf("    %s: leaf light impostor %.4f mesh %.4f from the camera's side, %.4f %.4f and %.4f %.4f from the sides, %.4f and %.4f from behind\n", reduced ? "reduced" : "clustered", imp_front, mesh_front, imp_sides[0],
                    imp_sides[1], mesh_sides[0], mesh_sides[1], imp_back, mesh_back);
        JAGE_CHECK(holds);
    }
}

// A dense crown whose normals point outwards, as foliage has them, seen halfway between two frames: what one leaf hides from the frame looks away as often as not,
// so the light from behind is the mesh's too; one draws the crown's own shadow on itself, a third the contact shadows, which find the mesh's leaves in the depth and nothing in a billboard.
JAGE_TEST(impostorgpu, a_dense_crown_is_lit_as_its_mesh_from_every_side) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    // the same area of leaves in large ones and in ones of two or three pixels
    struct Crown { const char* key; bool turning; int leaves; float half; };
    for (const auto& [key, turning, count, half] : {Crown{"dense-crown", false, 1500, 0.075f}, Crown{"dense-crown-turning", true, 1500, 0.075f}, Crown{"dense-crown-fine", true, 9375, 0.03f}}) {
        a::ImpostorPart crown;
        crown.mesh.name = "dense-crown";
        crown.surface.base_color[0] = crown.surface.base_color[1] = crown.surface.base_color[2] = 0.5f;
        crown.surface.smoothness = 0.0f;
        crown.surface.double_sided = true;
        crown.surface.flip_back_normals = turning;
        std::uint32_t seed = 4711;
        const auto next = [&seed] { seed = seed * 1103515245u + 12345u; return static_cast<float>((seed >> 8) & 1023u) / 511.5f - 1.0f; };
        const auto unit = [](a::Vec3 v) { const float l = std::max(std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z), 1e-3f); return a::Vec3{v.x / l, v.y / l, v.z / l}; };
        for (int leaves = 0; leaves < count;) {
            const a::Vec3 p{next(), next(), next()};
            const a::Vec3 n = unit({next(), next(), next()});
            if (p.x * p.x + p.y * p.y + p.z * p.z > 1.0f) continue;
            ++leaves;
            const a::Vec3 u = unit({n.z, 0.0f, -n.x}), v{n.y * u.z - n.z * u.y, n.z * u.x - n.x * u.z, n.x * u.y - n.y * u.x}, outwards = unit(p);
            const std::uint32_t base = static_cast<std::uint32_t>(crown.mesh.positions.size());
            const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
            for (const auto& c : corners) {
                const float a0 = c[0] * half, a1 = c[1] * half;
                crown.mesh.positions.push_back({p.x + u.x * a0 + v.x * a1, p.y + 1.2f + u.y * a0 + v.y * a1, p.z + u.z * a0 + v.z * a1});
                crown.mesh.normals.push_back(turning ? n : outwards);
                crown.mesh.uv0.push_back({0, 0});
            }
            for (const std::uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) crown.mesh.indices.push_back(base + k);
        }
        a::ImpostorSettings bake; bake.frames = 12; bake.frame_size = 128;
        std::string error;
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, key, crown, bake, {1.5f, 1.9f, 9.2f}, {0, 1.2f, 0}, 1.0f, error));
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* e = world.get<rn::Environment>(world.create(env_types));
        e->ambient_mode = rn::AmbientMode::Flat; e->ambient_sky_color = {0, 0, 0, 1}; e->reflection_intensity = 0.0f;
        world.get<rn::Camera>(s.camera)->msaa = 4;
        rn::RenderSettings settings = rn::test_scene_settings();
        settings.width = settings.height = 256;
        const char* const names[] = {"no shadows", "shadows", "contact shadows too"};
        double front = 0;  // the mesh's light with the sun behind the camera
        for (const int shadows : {0, 1, 2}) for (const float yaw : {10.0f, 100.0f, 190.0f}) {
            world.get<rn::Light>(s.sun)->shadows = shadows > 0;
            settings.depth_normals_prepass = shadows == 2;
            settings.contact_shadows = shadows == 2 ? rn::ContactShadowsTier::High : rn::ContactShadowsTier::Off;
            settings.contact_shadows_temporal = false;
            settings.impostor_march_steps = 24;
            world.get<jage::scene::Transform>(s.sun)->rotation = rn::quat_from_euler_degrees(-36, yaw, 0);
            world.advance_tick();
            double light[2] = {0, 0};
            for (int k = 0; k < 2; ++k) {
                settings.impostors = k == 1;
                std::vector<float> out;
                JAGE_CHECK(renderer.render_to_float(world, settings, out, error) && renderer.stats().impostors == static_cast<std::uint32_t>(k));
                for (std::size_t i = 0; i + 3 < out.size(); i += 4) light[k] += static_cast<double>(out[i + 1]);
            }
            const double ratio = light[1] / std::max(light[0], 1e-9);
            if (shadows == 0 && yaw < 90) front = light[0];
            std::printf("    %s leaves, normals %s, sun at %3.0f degrees, %s: the impostor holds %.3f of its mesh's light (%.0f)\n", count > 1500 ? "fine" : "large", turning ? "turn to the viewer" : "point outwards", static_cast<double>(yaw), names[shadows], ratio, light[0]);
            // from behind the mesh keeps so little that a share of it says nothing: a share of the light from the front
            JAGE_CHECK(front > 1000 && (yaw > 180 ? std::fabs(light[1] - light[0]) < 0.02 * front : std::fabs(ratio - 1) < (shadows > 0 ? 0.08 : 0.05)));
        }
    }
}

JAGE_TEST(impostorgpu, the_low_profile_draws_the_reduced_nearest_frame_variant) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    if (!rn::runs_low_profile(sh.device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    const std::string previous = jage::shaders::default_profile();
    jage::shaders::set_default_profile("low");
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{previous};
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    const rn::RenderSettings settings = rn::impostor_scene_settings("low");
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    JAGE_CHECK(is.blob.atlas_size == 512);
    std::vector<std::uint8_t> img, again;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostors >= 6);
    bool any = false;
    for (const rn::Bucket& b : renderer.buckets()) if (b.program == rn::Renderer::kImpostorProgram) { any = true; JAGE_CHECK((b.variant & rn::kLitReduced) != 0 && (b.variant & rn::kImpostorBlend) == 0 && (b.variant & rn::kImpostorParallax) == 0 && (b.variant & rn::kLitPcf1) != 0); }
    JAGE_CHECK(any);
    JAGE_CHECK(renderer.render_to_image(world, settings, again, error) && again == img);
    std::vector<std::uint8_t> ref;
    const std::string ref_file = std::string(JAGE_RENDERER_REFS) + "/impostors-low.rgba";
    const bool metal = sh.device->capabilities().backend == jage::rhi::Backend::Metal;
    // against the Metal reference on Metal (the desktop scene above carries the other backends' bound)
    if (jage::test::load_reference(ref_file, img, ref, metal) && metal) {
        const bool matches = rn::impostor_scene_matches_reference(img, ref, sh.device->capabilities().backend);
        if (!matches) jage::test::keep_actual(ref_file, img);
        JAGE_CHECK(matches);
    }
}

// An impostor bound for a scene mesh asset's renderers goes with the mesh: its binding, material and atlases at the frame start
// after a release that found the mesh unused. A streamed mesh's and a unit's sky outlive the unit and go with the world.
JAGE_TEST(impostorgpu, an_impostor_goes_with_the_scene_mesh_asset_it_draws_for) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorBlob blob;
    blob.settings.frames = 2;
    blob.settings.frame_size = 16;
    blob.frame_width = blob.frame_height = 16;
    blob.atlas_width = blob.atlas_height = blob.atlas_size = 32;
    blob.radius = 1;
    blob.covered_texels = 32 * 32;
    for (std::uint32_t i = 0; i < 32 * 32; ++i) {
        const std::uint8_t px[4] = {200, 100, 50, 255}, n[4] = {255, 128, 128, 255};
        for (int k = 0; k < 4; ++k) { blob.albedo.push_back(px[k]); blob.normal.push_back(n[k]); }
        blob.depth.push_back(128);
    }
    for (std::uint32_t i = 0; i < 16 * 16; ++i) {
        const std::uint8_t s[4] = {0, 128, 0, 255};
        for (int k = 0; k < 4; ++k) blob.surface.push_back(s[k]);
    }
    a::ImpostorTextures textures;
    std::string error;
    JAGE_CHECK(a::encode_impostor_textures(blob, jage::shaders::default_profile(), textures, error));
    constexpr std::uint64_t kMesh = 0x5e1ea5e0000004a1ull, kKey = 0x5e1ea5e0000004a2ull;
    const std::uint32_t material = renderer.add_impostor("impostor/release-test", blob, textures);
    JAGE_CHECK(material != 0xFFFFFFFFu);
    // nobody asks for an atlas's mean, so none is decoded for it
    for (const char* const array : {"#albedo", "#normal", "#surface", "#depth"}) {
        const std::uint32_t atlas = renderer.textures().find(std::string("impostor/release-test") + array);
        JAGE_CHECK(atlas != 0 && !renderer.textures().mean(atlas).known);
    }
    renderer.bind_mesh(kMesh, renderer.meshes().add_primitive("impostor-release/cube", rn::make_cube(1)));
    renderer.own_asset(kMesh, rn::Renderer::AssetOwner::Scenes, {"impostor-release/cube"});
    renderer.bind_impostor(kKey, material);
    renderer.own_impostor(kMesh, kKey, "impostor/release-test", rn::Renderer::AssetOwner::Scenes);
    (void)renderer.release_all_streamed();
    JAGE_CHECK(renderer.impostor_bound(kKey) && renderer.bound_mesh(kMesh) != 0);
    const std::uint64_t freed = renderer.asset_counts().freed_environment;
    renderer.release_unused_assets(jage::scene::AssetUsers(std::vector<std::uint64_t>{kMesh}));
    jage::ecs::World world;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = 32;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error));
    JAGE_CHECK(!renderer.impostor_bound(kKey) && renderer.bound_mesh(kMesh) == 0 && renderer.asset_counts().freed_environment == freed + 1);
    JAGE_CHECK(renderer.materials().find("impostor/release-test") == 0xFFFFFFFFu && renderer.textures().find("impostor/release-test#albedo") == 0);

    constexpr std::uint64_t kSky = 0x5e1ea5e0000004a3ull;
    constexpr auto streamed = rn::Renderer::AssetOwner::Streamed;
    const std::size_t before = renderer.textures().count();
    renderer.bind_mesh(kMesh, renderer.meshes().add_primitive("impostor-release/cube", rn::make_cube(1)));
    renderer.own_asset(kMesh, streamed, {"impostor-release/cube"});
    renderer.bind_impostor(kKey, renderer.add_impostor("impostor/release-test", blob, textures));
    renderer.own_impostor(kMesh, kKey, "impostor/release-test", streamed);
    renderer.bind_skybox(kSky, rn::default_sky());
    renderer.own_asset(kSky, streamed);
    const std::uint64_t unit[] = {kMesh, kSky};
    (void)renderer.release_streamed_assets(unit);
    JAGE_CHECK(renderer.bound_mesh(kMesh) == 0 && renderer.impostor_bound(kKey) && renderer.skybox_bound(kSky) && renderer.textures().count() > before);
    (void)renderer.release_all_streamed();
    JAGE_CHECK(!renderer.impostor_bound(kKey) && !renderer.skybox_bound(kSky) && renderer.textures().count() == before);
}

// screen_fraction is a share of the view for the bounding sphere: a turned object starts its impostor at the same distance, on both stages.
JAGE_TEST(impostorgpu, turning_an_object_leaves_its_impostors_distance_on_both_stages) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    a::ImpostorSettings bake;
    bake.frames = 8; bake.frame_size = 64;
    const float starts = std::sqrt(0.75f) / (0.2f * std::tan(15 * 3.14159265f / 180));  // the unit cube's sphere at a 30 degree view
    std::string error;
    for (const float yaw : {0.0f, 45.0f}) for (const float share : {0.98f, 1.02f}) for (const std::uint32_t lines : {128u, 256u}) {
        jage::ecs::World world;
        Single one;
        JAGE_CHECK(build_single(*sh.renderer, world, one, "coloured-cube-turned", coloured_cube(), bake, {0, 0, starts * share}, {0, 0, 0}, 0.2f, error));
        world.get<jage::scene::Transform>(one.object)->rotation = rn::quat_from_euler_degrees(0, yaw, 0);
        world.advance_tick();
        rn::RenderSettings settings = rn::impostor_scene_settings();
        settings.width = lines; settings.height = lines;
        for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
            settings.cull_stage = stage;
            std::vector<std::uint8_t> img;
            JAGE_CHECK(sh.renderer->render_to_image(world, settings, img, error));
            const bool drawn = sh.renderer->stats().impostors == 1;
            if (drawn != (share > 1)) std::printf("    yaw %.0f, %u lines, %.2f of the distance: impostor %d\n", static_cast<double>(yaw), lines, static_cast<double>(share), drawn ? 1 : 0);
            JAGE_CHECK(drawn == (share > 1));
        }
    }
}

// A mirrored instance (det < 0) keeps flipped = false on its billboard impostor LOD while its mesh LOD flips.
JAGE_TEST(impostorgpu, mirrored_instance_impostor_lod_stays_unflipped) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    const rn::RenderSettings settings = rn::impostor_scene_settings();
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    for (const jage::ecs::Entity e : is.trees) {
        if (auto* t = world.get<jage::scene::Transform>(e)) t->scale.x = -std::abs(t->scale.x);
    }
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error) && renderer.stats().impostors >= 6);
    bool saw_impostor = false, saw_flipped_mesh = false;
    for (const rn::Bucket& b : renderer.buckets()) {
        if (b.program == rn::Renderer::kImpostorProgram) {
            saw_impostor = true;
            JAGE_CHECK(!b.flipped);
        } else if (b.flipped) {
            saw_flipped_mesh = true;
        }
    }
    JAGE_CHECK(saw_impostor && saw_flipped_mesh);
}

namespace {
// A device that samples no ASTC format, as a desktop GPU or an emulator without it.
class NoAstcDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    explicit NoAstcDevice(std::unique_ptr<jage::rhi::Device> inner) : ForwardingDevice(std::move(inner), "no-astc") {}
    bool supports_format(jage::rhi::Format f, std::uint32_t u) const noexcept override { return !jage::rhi::format_is_astc(f) && ForwardingDevice::supports_format(f, u); }
    std::vector<jage::rhi::TextureDesc> created;
    jage::rhi::TextureHandle create_texture(const jage::rhi::TextureDesc& d, std::span<const std::uint8_t> i) override { created.push_back(d); return ForwardingDevice::create_texture(d, i); }
};
struct Warnings { std::vector<std::string> lines; };
void keep_warning(const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Warnings*>(user)->lines.emplace_back(d.message); }
}  // namespace

// A mobile impostor atlas (ASTC 6x6, partial blocks at every level) keeps its mips where ASTC samples and decodes to RGBA8 with a warning where it does not.
JAGE_TEST(impostor, an_astc_atlas_on_a_device_without_astc_decodes_to_rgba8_and_says_so) {
    if (!a::astc_encoder_available()) { std::printf("    a build without the ASTC encoder: skipped\n"); return; }
    a::Image img;
    img.width = img.height = 64; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(64 * 64 * 4);
    for (std::size_t i = 0; i < img.pixels.size(); ++i) img.pixels[i] = static_cast<std::uint8_t>(i % 4 == 3 ? 255 : (i * 37 / 4) & 0xFF);
    a::TextureBlob blob;
    blob.format = jage::rhi::Format::ASTC6x6Srgb;
    blob.width = blob.height = 64;
    blob.srgb = true;
    std::uint64_t rgba_bytes = 0;
    for (const a::Image& level : a::build_mips(img, a::TextureRole::Color, 0)) {
        a::TextureMip m{level.width, level.height, {}};
        std::string error;
        JAGE_CHECK(a::encode_texture(level, a::TextureRole::Color, blob.format, 0, m.bytes, error));
        rgba_bytes += static_cast<std::uint64_t>(level.width) * level.height * 4;
        blob.mips.push_back(std::move(m));
    }
    JAGE_CHECK(blob.mips.size() == 7);
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    {
        std::unique_ptr<jage::rhi::Device> plain = jage::rhi::create_device(dd);
        rn::TextureStore store(*plain);
        JAGE_CHECK(store.add_encoded_array("atlas", std::span<const a::TextureBlob>(&blob, 1)) != 0 && store.mip_count("atlas") == 7 && store.decoded_textures().textures == 0);
    }
    NoAstcDevice dev(jage::rhi::create_device(dd));
    Warnings warnings;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(keep_warning, &warnings);
    {
        rn::TextureStore store(dev);
        JAGE_CHECK(store.add_encoded_array("atlas", std::span<const a::TextureBlob>(&blob, 1)) != 0 && store.mip_count("atlas") == 7);
        JAGE_CHECK(store.add_encoded_array("atlas-2", std::span<const a::TextureBlob>(&blob, 1)) != 0);
        JAGE_CHECK(store.decoded_textures().textures == 2 && store.decoded_textures().bytes == 2 * rgba_bytes);
    }
    jage::core::set_diagnostic_sink(previous, previous_user);
    JAGE_CHECK(std::any_of(dev.created.begin(), dev.created.end(), [](const jage::rhi::TextureDesc& d) { return d.format == jage::rhi::Format::RGBA8Srgb && d.mips == 7 && d.width == 64; }));
    JAGE_CHECK(std::none_of(dev.created.begin(), dev.created.end(), [](const jage::rhi::TextureDesc& d) { return jage::rhi::format_is_astc(d.format); }));
    JAGE_CHECK(warnings.lines.size() == 2);
    if (warnings.lines.size() == 2) {
        std::printf("    %s\n", warnings.lines[1].c_str());
        JAGE_CHECK(warnings.lines[1].find("astc-6x6-srgb") != std::string::npos && warnings.lines[1].find("2 textures") != std::string::npos && warnings.lines[1].find("MiB") != std::string::npos);
    }
}


// Impostor shadow passes in debug views of groups 1..6 strip kLitDebug and share play shadow stages without building a group-0 debug fragment.
JAGE_TEST(impostorgpu, debug_view_impostor_shadows_share_play_shadow_stages) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor rendering")) return;
    rn::Renderer& renderer = *sh.renderer;
    std::string error;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::impostor_scene_settings();
    rn::ImpostorScene is;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, settings));
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    JAGE_CHECK(renderer.stats().impostor_shadow_draws >= 1);
    const jage::test::TempDir log_tmp("impostor-debug-shadow.log", false);
    jage::shaders::set_request_log(log_tmp.path());
    settings.debug_view = 1u;  // group 3 (shadow terms)
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, img, error));
    jage::shaders::set_request_log("");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log_tmp.path(), text));
    std::size_t group3_impostor = 0, spurious_group0_impostor = 0, new_shadow_stage = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.find("impostor.slang") == std::string::npos) continue;
        if (line.find("fsImpostor<") != std::string::npos) {
            if (line.find("JAGE_DEBUG_GROUP=3") != std::string::npos) ++group3_impostor;
            else ++spurious_group0_impostor;
        }
        if (line.find("vsShadow") != std::string::npos || line.find("fsShadow") != std::string::npos) ++new_shadow_stage;
    }
    std::printf("    debug view 1 impostor requests: group3=%zu, spurious_group0=%zu, shadow_stages=%zu\n",
                group3_impostor, spurious_group0_impostor, new_shadow_stage);
    JAGE_CHECK(group3_impostor >= 1 && spurious_group0_impostor == 0 && new_shadow_stage == 0);
}


namespace {
a::MeshPrimitive make_capture_box(const char* name, float x0, float y0, float z0, float x1, float y1, float z1) {
    a::MeshPrimitive m;
    m.name = name;
    struct Face { a::Vec3 p[4]; a::Vec3 n; };
    const Face faces[6] = {
        {{{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}}, {0, 0, 1}},
        {{{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}}, {0, 0, -1}},
        {{{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}}, {1, 0, 0}},
        {{{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}}, {-1, 0, 0}},
        {{{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}}, {0, 1, 0}},
        {{{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}}, {0, -1, 0}},
    };
    for (int f = 0; f < 6; ++f) {
        const std::uint32_t base = static_cast<std::uint32_t>(m.positions.size());
        const a::Vec2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (int k = 0; k < 4; ++k) {
            m.positions.push_back(faces[f].p[k]);
            m.normals.push_back(faces[f].n);
            m.uv0.push_back(uvs[k]);
        }
        m.indices.insert(m.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    a::generate_tangents(m);
    return m;
}

std::string find_or_add_sg_block(jage::shadergraph::Graph& g, std::string_view desc, std::string& error) {
    for (const std::string& id : g.fragment_blocks)
        if (const auto* n = g.find_node(id); n != nullptr && n->setting("descriptor") == desc) return id;
    std::string id;
    (void)jage::shadergraph::add_block(g, desc, id, error);
    return id;
}
}  // namespace

JAGE_TEST(impostorgpu, a_graph_bakes_forward_screen_depth_into_the_blue_channel) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor capture")) return;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    constexpr auto key = "capture-screen-depth";
    sg::Graph g = sg::new_graph(key, sg::TargetMaterial::Lit);
    std::string error, pos, screen;
    const auto color = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(json::Object{{"space", json::Value("view")}}), pos, error));
    json::Object transform{{"from", json::Value("view")}, {"to", json::Value("screen")}, {"conversion", json::Value("position")}};
    JAGE_CHECK(sg::add_node(g, "Transform", 0, 0, json::Value(std::move(transform)), screen, error));
    JAGE_CHECK(sg::connect(g, pos, 0, screen, 0, error) && sg::connect(g, screen, 1, color, 0, error));
    std::vector<std::string> issues;
    rn::ImpostorCapturePart part;
    part.mesh = make_capture_box(key, -0.6f, -0.8f, -0.6f, 0.6f, 0.8f, 0.6f);
    part.material = rn::add_graph_material(sh.renderer->materials(), sh.renderer->textures(), key, g, key, sg::default_material(g, key, key), {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(part.material != 0xFFFFFFFFu);
    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 64; s.supersample = 1;
    a::ImpostorBlob blob;
    JAGE_CHECK(sh.renderer->capture_impostor(std::span<const rn::ImpostorCapturePart>(&part, 1), s, blob, error));
    JAGE_CHECK(blob.albedo.size() == 4 * blob.depth.size());
    std::size_t checked = 0, wrong = 0;
    for (std::size_t i = 0; i < blob.depth.size() && i < blob.albedo.size() / 4; ++i) {
        if (blob.depth[i] == 0) continue;
        // The atlas encodes distance towards the eye in diameters. The projection spans three radii.
        const float offset = (static_cast<float>(blob.depth[i]) - 128.0f) / 254.0f;
        if (std::abs(offset) < 0.125f) continue;
        const int expected = a::linear_to_srgb8(0.5f - offset * (2.0f / 3.0f));
        if (std::abs(static_cast<int>(blob.albedo[4 * i + 2]) - expected) > 2) ++wrong;
        ++checked;
    }
    JAGE_CHECK(checked > 0 && wrong == 0);
}

// A Lit-equivalent shader graph captures the same atlas channels as the CPU Lit bake (within 2 levels on all but 0.1%).
JAGE_TEST(impostorgpu, a_graph_equal_to_lit_captures_the_cpu_bakes_atlas) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor capture")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    // Solid textured cube with albedo, metallic, smoothness and occlusion matching Lit exactly.
    a::ImpostorPart cpu_part;
    cpu_part.mesh = make_capture_box("lit-cube", -0.6f, -0.8f, -0.6f, 0.6f, 0.8f, 0.6f);
    cpu_part.surface.base_color[0] = 0.42f; cpu_part.surface.base_color[1] = 0.64f; cpu_part.surface.base_color[2] = 0.25f; cpu_part.surface.base_color[3] = 1.0f;
    cpu_part.surface.metallic = 0.25f;
    cpu_part.surface.smoothness = 0.60f;
    cpu_part.surface.double_sided = false;
    a::Image base_tex;
    base_tex.width = 16; base_tex.height = 16; base_tex.format = a::PixelFormat::RGBA8; base_tex.srgb = true;
    base_tex.pixels.resize(16 * 16 * 4);
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
        const std::size_t o = (static_cast<std::size_t>(y) * 16 + x) * 4;
        base_tex.pixels[o] = static_cast<std::uint8_t>(160 + (x * 5));
        base_tex.pixels[o + 1] = static_cast<std::uint8_t>(140 + (y * 6));
        base_tex.pixels[o + 2] = static_cast<std::uint8_t>(120 + ((x + y) * 3));
        base_tex.pixels[o + 3] = 255;
    }
    cpu_part.surface.base_map = base_tex;

    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 64; s.supersample = 2;
    a::ImpostorBlob cpu_blob;
    std::string error;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&cpu_part, 1), s, cpu_blob, error));

    sg::Graph g = sg::new_graph("capture-lit-eq", sg::TargetMaterial::Lit);
    std::string prop_tex, prop_col, prop_met, prop_smo, samp, mul_id;
    sg::Property p_tex; p_tex.name = "BaseMap"; p_tex.reference = "_BaseMap"; p_tex.type = sg::PropertyType::Texture2D;
    sg::Property p_col; p_col.name = "BaseColor"; p_col.reference = "_BaseColor"; p_col.type = sg::PropertyType::Color;
    p_col.hdr = true;
    p_col.value = {0.42f, 0.64f, 0.25f, 1.0f};
    sg::Property p_met; p_met.name = "Metallic"; p_met.reference = "_Metallic"; p_met.type = sg::PropertyType::Float; p_met.value[0] = 0.25f;
    sg::Property p_smo; p_smo.name = "Smoothness"; p_smo.reference = "_Smoothness"; p_smo.type = sg::PropertyType::Float; p_smo.value[0] = 0.60f;
    p_tex.id = "p0"; p_col.id = "p1"; p_met.id = "p2"; p_smo.id = "p3";
    g.properties.push_back(p_tex); g.properties.push_back(p_col); g.properties.push_back(p_met); g.properties.push_back(p_smo);
    auto prop_node = [&](const char* pid, std::string& id) {
        json::Object o; o.emplace_back("property", json::Value(pid));
        return sg::add_node(g, "Property", 0, 0, json::Value(std::move(o)), id, error);
    };
    JAGE_CHECK(prop_node("p0", prop_tex) && prop_node("p1", prop_col) && prop_node("p2", prop_met) && prop_node("p3", prop_smo));
    JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), samp, error));
    JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, json::Value(json::Object{}), mul_id, error));
    const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
    const std::string b_met = find_or_add_sg_block(g, "SurfaceDescription.Metallic", error);
    const std::string b_smo = find_or_add_sg_block(g, "SurfaceDescription.Smoothness", error);
    JAGE_CHECK(sg::connect(g, prop_tex, 0, samp, 1, error) && sg::connect(g, samp, 0, mul_id, 0, error) && sg::connect(g, prop_col, 0, mul_id, 1, error));
    JAGE_CHECK(sg::connect(g, mul_id, 2, b_base, 0, error) && sg::connect(g, prop_met, 0, b_met, 0, error) && sg::connect(g, prop_smo, 0, b_smo, 0, error));

    json::Value mat = sg::default_material(g, "capture-lit-eq", "capture-lit-eq");
    if (json::Value* textures_v = mat.find("textures"); textures_v != nullptr && textures_v->type() == json::Type::Object) {
        textures_v->set("_BaseMap", json::Value("mem/lit-eq-base"));
    } else {
        json::Object tmap; tmap.emplace_back("_BaseMap", json::Value("mem/lit-eq-base"));
        mat.set("textures", json::Value(std::move(tmap)));
    }
    const rn::MaterialTextureLoader load = [&](const std::string& ref, a::Image& img) {
        if (ref == "mem/lit-eq-base") { img = base_tex; return true; }
        return false;
    };
    std::vector<std::string> mat_issues;
    const std::uint32_t gmat = rn::add_graph_material(renderer.materials(), renderer.textures(), "capture-lit-eq", g, "capture-lit-eq", mat, load, sg::GenerateOptions{}, mat_issues);
    JAGE_CHECK(gmat != 0xFFFFFFFFu);

    rn::ImpostorCapturePart gp;
    gp.mesh = cpu_part.mesh;
    gp.material = gmat;
    gp.double_sided = false;
    a::ImpostorBlob gpu_blob;
    std::vector<std::string> cap_issues;
    JAGE_CHECK(renderer.capture_impostor(std::span<const rn::ImpostorCapturePart>(&gp, 1), s, gpu_blob, error, &cap_issues));
    if (!error.empty()) std::printf("    capture error: %s\n", error.c_str());
    JAGE_CHECK(gpu_blob.frame_width == cpu_blob.frame_width && gpu_blob.frame_height == cpu_blob.frame_height);
    JAGE_CHECK(gpu_blob.albedo.size() == cpu_blob.albedo.size() && gpu_blob.normal.size() == cpu_blob.normal.size() && gpu_blob.depth.size() == cpu_blob.depth.size() && gpu_blob.surface.size() == cpu_blob.surface.size());

    auto check_channel = [](const char* name, std::span<const std::uint8_t> a_bytes, std::span<const std::uint8_t> b_bytes, std::size_t stride) {
        const std::size_t n = a_bytes.size() / stride;
        std::size_t off = 0;
        for (std::size_t i = 0; i < n; ++i) {
            bool bad = false;
            for (std::size_t c = 0; c < stride; ++c)
                if (std::abs(static_cast<int>(a_bytes[i * stride + c]) - static_cast<int>(b_bytes[i * stride + c])) > 2) { bad = true; break; }
            if (bad) ++off;
        }
        std::printf("    %s: %zu of %zu texels beyond 2 levels (%.3f%%)\n", name, off, n, 100.0 * static_cast<double>(off) / static_cast<double>(std::max<std::size_t>(n, 1)));
        return off * 1000 <= n;
    };
    JAGE_CHECK(check_channel("albedo", gpu_blob.albedo, cpu_blob.albedo, 4));
    JAGE_CHECK(check_channel("normal", gpu_blob.normal, cpu_blob.normal, 4));
    JAGE_CHECK(check_channel("depth", gpu_blob.depth, cpu_blob.depth, 1));
    JAGE_CHECK(check_channel("surface", gpu_blob.surface, cpu_blob.surface, 4));
}

// A three-submesh tree (Lit bark + two ShaderGraph crown parts, one translucent) captures into one atlas set.
JAGE_TEST(impostorgpu, a_three_submesh_tree_with_a_lit_part_captures_one_atlas_set) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor capture")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    // p0: Lit opaque brown trunk
    rn::GpuMaterial bark;
    bark.base_color[0] = 0.35f; bark.base_color[1] = 0.18f; bark.base_color[2] = 0.08f; bark.base_color[3] = 1.0f;
    bark.smoothness = 0.2f;
    std::vector<std::string> issues;
    const std::uint32_t m_bark = renderer.materials().add("tree3/bark", bark, "Lit", false, false);
    JAGE_CHECK(m_bark != 0xFFFFFFFFu);

    // p1: ShaderGraph opaque branch cluster
    std::string error;
    sg::Graph g1 = sg::new_graph("tree3-branch", sg::TargetMaterial::Lit);
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color; c.value = {0.10f, 0.35f, 0.08f, 1.0f};
        c.id = "p0"; g1.properties.push_back(c);
        std::string pn;
        json::Object o; o.emplace_back("property", json::Value("p0"));
        JAGE_CHECK(sg::add_node(g1, "Property", 0, 0, json::Value(std::move(o)), pn, error));
        const std::string b_base = find_or_add_sg_block(g1, "SurfaceDescription.BaseColor", error);
        JAGE_CHECK(sg::connect(g1, pn, 0, b_base, 0, error));
    }
    const std::uint32_t m_branch = rn::add_graph_material(renderer.materials(), renderer.textures(), "tree3/branch", g1, "tree3/branch", sg::default_material(g1, "tree3/branch", "tree3/branch"), {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(m_branch != 0xFFFFFFFFu);

    // p2: ShaderGraph translucent crown leaves
    sg::Graph g2 = sg::new_graph("tree3-leaf", sg::TargetMaterial::Lit);
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color; c.value = {0.22f, 0.58f, 0.12f, 1.0f};
        c.id = "p0"; g2.properties.push_back(c);
        std::string pn, pos, nrm, cf;
        json::Object o; o.emplace_back("property", json::Value("p0"));
        JAGE_CHECK(sg::add_node(g2, "Property", 0, 0, json::Value(std::move(o)), pn, error));
        json::Object ps, ns; ps.emplace_back("space", json::Value("world")); ns.emplace_back("space", json::Value("world"));
        JAGE_CHECK(sg::add_node(g2, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::add_node(g2, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error));
        json::Object cf_s;
        cf_s.emplace_back("function", json::Value("LeafTrans"));
        cf_s.emplace_back("source_type", json::Value("string"));
        cf_s.emplace_back("body", json::Value("Out = sg_light_translucency(PositionWS, NormalWS, 0.3, 2.0, 1.0, 0.2, 0.7) * BaseColor * 0.75;"));
        auto port = [](std::int64_t id, const char* name) { json::Object p; p.emplace_back("id", json::Value(id)); p.emplace_back("name", json::Value(name)); p.emplace_back("type", json::Value("vector3")); return json::Value(std::move(p)); };
        json::Array ins, outs; ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS")); ins.push_back(port(2, "BaseColor")); outs.push_back(port(3, "Out"));
        cf_s.emplace_back("inputs", json::Value(std::move(ins))); cf_s.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g2, "CustomFunction", 0, 0, json::Value(std::move(cf_s)), cf, error));
        const std::string b_base = find_or_add_sg_block(g2, "SurfaceDescription.BaseColor", error);
        const std::string b_emi = find_or_add_sg_block(g2, "SurfaceDescription.Emission", error);
        JAGE_CHECK(sg::connect(g2, pn, 0, b_base, 0, error) && sg::connect(g2, pos, 0, cf, 0, error) && sg::connect(g2, nrm, 0, cf, 1, error) && sg::connect(g2, pn, 0, cf, 2, error) && sg::connect(g2, cf, 3, b_emi, 0, error));
    }
    const std::uint32_t m_leaf = rn::add_graph_material(renderer.materials(), renderer.textures(), "tree3/leaf", g2, "tree3/leaf", sg::default_material(g2, "tree3/leaf", "tree3/leaf"), {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(m_leaf != 0xFFFFFFFFu);

    rn::ImpostorCapturePart parts[3];
    parts[0].mesh = make_capture_box("p0-bark", -0.25f, 0.0f, -0.25f, 0.25f, 1.5f, 0.25f);
    parts[0].material = m_bark;
    parts[1].mesh = make_capture_box("p1-branch", -0.7f, 1.3f, -0.7f, 0.7f, 2.0f, 0.7f);
    parts[1].material = m_branch;
    parts[2].mesh = make_capture_box("p2-leaf", -1.1f, 1.9f, -1.1f, 1.1f, 3.0f, 1.1f);
    parts[2].material = m_leaf;

    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 64; s.supersample = 2;
    a::ImpostorBlob blob;
    std::vector<std::string> cap_issues;
    JAGE_CHECK(renderer.capture_impostor(parts, s, blob, error, &cap_issues));
    if (!error.empty()) std::printf("    tree3 error: %s\n", error.c_str());
    JAGE_CHECK(blob.covered_texels > 1000 && blob.transmission_scale > 0.6f && blob.transmission_scale < 0.9f);
    JAGE_CHECK(std::fabs(blob.translucency[0] - 0.3f) < 0.01f && std::fabs(blob.translucency[1] - 2.0f) < 0.01f &&
               std::fabs(blob.translucency[2] - 1.0f) < 0.01f && std::fabs(blob.translucency[3] - 0.2f) < 0.01f &&
               std::fabs(blob.translucency[4] - 0.7f) < 0.01f);
    // Check brown bark pixels exist with T == 0 and green leaf pixels exist with T > 0
    std::size_t bark_zero_t = 0, leaf_pos_t = 0;
    const std::uint32_t sw = blob.atlas_width / 2, sh_h = blob.atlas_height / 2;
    for (std::uint32_t y = 0; y < sh_h; ++y) for (std::uint32_t x = 0; x < sw; ++x) {
        const std::size_t ao = (static_cast<std::size_t>(y * 2) * blob.atlas_width + x * 2) * 4;
        if (blob.albedo[ao + 3] < 200) continue;
        const std::uint8_t r = blob.albedo[ao], g = blob.albedo[ao + 1], b = blob.albedo[ao + 2];
        const std::uint8_t t = blob.surface[(static_cast<std::size_t>(y) * sw + x) * 4 + 2];
        if (r > g + 20 && r > b + 30 && t == 0) ++bark_zero_t;
        if (g > r + 20 && t > 180) ++leaf_pos_t;
    }
    std::printf("    tree3: covered %u, bark(T=0) %zu, leaf(T>180) %zu, T_scale %.3f\n", blob.covered_texels, bark_zero_t, leaf_pos_t, static_cast<double>(blob.transmission_scale));
    JAGE_CHECK(bark_zero_t > 100 && leaf_pos_t > 200);
    JAGE_CHECK(renderer.add_impostor("tree3-impostor", blob) != 0xFFFFFFFFu);
}

// A leaf whose albedo has blue == 0 keeps exact translucency arguments and unit tint without division by zero; bark beside it does not enter the mean.
JAGE_TEST(impostorgpu, a_leaf_without_blue_keeps_its_translucency_arguments) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor capture")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    rn::GpuMaterial bark;
    bark.base_color[0] = 0.30f; bark.base_color[1] = 0.15f; bark.base_color[2] = 0.05f; bark.base_color[3] = 1.0f;
    std::vector<std::string> issues;
    const std::uint32_t m_bark = renderer.materials().add("noblue/bark", bark, "Lit", false, false);
    JAGE_CHECK(m_bark != 0xFFFFFFFFu);

    std::string error;
    sg::Graph g = sg::new_graph("noblue-leaf", sg::TargetMaterial::Lit);
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color;
        c.value = {0.45f, 0.72f, 0.0f, 1.0f};  // strictly zero blue!
        c.id = "p0"; g.properties.push_back(c);
        std::string pn, pos, nrm, cf;
        json::Object o; o.emplace_back("property", json::Value("p0"));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(o)), pn, error));
        json::Object ps, ns; ps.emplace_back("space", json::Value("world")); ns.emplace_back("space", json::Value("world"));
        JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::add_node(g, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error));
        json::Object cf_s;
        cf_s.emplace_back("function", json::Value("NoBlueLeaf"));
        cf_s.emplace_back("source_type", json::Value("string"));
        cf_s.emplace_back("body", json::Value("float tb = sg_terrain_base_blend(PositionWS, NormalWS, 1.2, 0.8, 0.6, 0.5); Out = sg_light_translucency(PositionWS, NormalWS, 0.35, 2.5, 0.9, 0.25, 0.65) * BaseColor * 0.8 + float3(tb, tb, tb);"));
        auto port = [](std::int64_t id, const char* name) { json::Object p; p.emplace_back("id", json::Value(id)); p.emplace_back("name", json::Value(name)); p.emplace_back("type", json::Value("vector3")); return json::Value(std::move(p)); };
        json::Array ins, outs; ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS")); ins.push_back(port(2, "BaseColor")); outs.push_back(port(3, "Out"));
        cf_s.emplace_back("inputs", json::Value(std::move(ins))); cf_s.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(cf_s)), cf, error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        const std::string b_emi = find_or_add_sg_block(g, "SurfaceDescription.Emission", error);
        JAGE_CHECK(sg::connect(g, pn, 0, b_base, 0, error) && sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, nrm, 0, cf, 1, error) && sg::connect(g, pn, 0, cf, 2, error) && sg::connect(g, cf, 3, b_emi, 0, error));
    }
    const std::uint32_t m_leaf = rn::add_graph_material(renderer.materials(), renderer.textures(), "noblue/leaf", g, "noblue/leaf", sg::default_material(g, "noblue/leaf", "noblue/leaf"), {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(m_leaf != 0xFFFFFFFFu);

    rn::ImpostorCapturePart parts[2];
    parts[0].mesh = make_capture_box("bark", -0.35f, -1.0f, -0.35f, 0.35f, 0.0f, 0.35f);
    parts[0].material = m_bark;
    parts[1].mesh = make_capture_box("leaf", -0.8f, 0.1f, -0.8f, 0.8f, 1.0f, 0.8f);
    parts[1].material = m_leaf;

    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 64; s.supersample = 2;
    a::ImpostorBlob blob;
    std::vector<std::string> cap_issues;
    JAGE_CHECK(renderer.capture_impostor(parts, s, blob, error, &cap_issues));
    std::printf("    noblue: trans=(%.3f %.3f %.3f %.3f %.3f) T_scale=%.3f tint=(%.3f %.3f %.3f) tb=(%.2f %.2f %.2f %.2f)\n",
                static_cast<double>(blob.translucency[0]), static_cast<double>(blob.translucency[1]), static_cast<double>(blob.translucency[2]),
                static_cast<double>(blob.translucency[3]), static_cast<double>(blob.translucency[4]), static_cast<double>(blob.transmission_scale),
                static_cast<double>(blob.transmission_tint[0]), static_cast<double>(blob.transmission_tint[1]), static_cast<double>(blob.transmission_tint[2]),
                static_cast<double>(blob.terrain_blend[0]), static_cast<double>(blob.terrain_blend[1]), static_cast<double>(blob.terrain_blend[2]), static_cast<double>(blob.terrain_blend[3]));
    JAGE_CHECK(std::fabs(blob.translucency[0] - 0.35f) < 0.01f && std::fabs(blob.translucency[1] - 2.5f) < 0.01f &&
               std::fabs(blob.translucency[2] - 0.9f) < 0.01f && std::fabs(blob.translucency[3] - 0.25f) < 0.01f &&
               std::fabs(blob.translucency[4] - 0.65f) < 0.01f);
    JAGE_CHECK(std::fabs(blob.transmission_scale - 0.8f) < 0.03f);
    JAGE_CHECK(std::fabs(blob.transmission_tint[0] - 1.0f) < 0.03f && std::fabs(blob.transmission_tint[1] - 1.0f) < 0.03f && std::fabs(blob.transmission_tint[2] - 1.0f) < 0.03f);
    JAGE_CHECK(std::fabs(blob.terrain_blend[0] - 1.2f) < 0.01f && std::fabs(blob.terrain_blend[1] - 0.8f) < 0.01f &&
               std::fabs(blob.terrain_blend[2] - 0.6f) < 0.01f && std::fabs(blob.terrain_blend[3] - 0.5f) < 0.01f);
    // Pure albedo stays unblended (emission is 0 because sg_terrain_base_blend returned 0 and sg_light_translucency pass 0 returned 0)
    JAGE_CHECK(blob.emission.empty() && blob.emission_scale == 0.0f);
}


// A backlit translucent crown glows like its mesh within 12.5 levels over the union silhouette box (both desktop and low_forms).
// `sky`: no sun and a graph that adds the indirect light from behind the leaf, whose impostor keeps the mean light of the mesh.
static void backlit_crown(bool leaf, bool sky = false) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor translucency")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    const a::ImpostorPart tree = rn::make_impostor_tree();
    const std::string tag = sky ? "skylit" : leaf ? "backlit-target" : "backlit";
    std::string error;
    sg::Graph g = sg::new_graph(tag, sg::TargetMaterial::Lit);
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color;
        c.hdr = true; c.value = {0.22f, 0.56f, 0.14f, 1.0f};
        c.id = "p0"; g.properties.push_back(c);
        std::string pn, pos, nrm, cf;
        json::Object o; o.emplace_back("property", json::Value("p0"));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(o)), pn, error));
        if (leaf) {
            g.target.subsurface = sg::SubsurfaceMode::Leaf;
            const std::string base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
            JAGE_CHECK(sg::connect(g, pn, 0, base, 0, error));
        } else {
        json::Object ps, ns; ps.emplace_back("space", json::Value("world")); ns.emplace_back("space", json::Value("world"));
        JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::add_node(g, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error));
        json::Object cf_s;
        cf_s.emplace_back("function", json::Value("CrownTrans"));
        cf_s.emplace_back("source_type", json::Value("string"));
        std::string body = "Out = sg_light_translucency(PositionWS, NormalWS, 0.3, 2.0, 1.0, 0.2, 0.7) * BaseColor * 0.85;";
        if (sky) body += " Out += sg_baked_gi(PositionWS, -NormalWS, uint2(0, 0), float2(0, 0), float2(0, 0), true) * BaseColor * float3(0.425, 0.85, 0.34);";
        cf_s.emplace_back("body", json::Value(std::move(body)));
        auto port = [](std::int64_t id, const char* name) { json::Object pt; pt.emplace_back("id", json::Value(id)); pt.emplace_back("name", json::Value(name)); pt.emplace_back("type", json::Value("vector3")); return json::Value(std::move(pt)); };
        json::Array ins, outs; ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS")); ins.push_back(port(2, "BaseColor")); outs.push_back(port(3, "Out"));
        cf_s.emplace_back("inputs", json::Value(std::move(ins))); cf_s.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(cf_s)), cf, error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        const std::string b_emi = find_or_add_sg_block(g, "SurfaceDescription.Emission", error);
        JAGE_CHECK(sg::connect(g, pn, 0, b_base, 0, error) && sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, nrm, 0, cf, 1, error) && sg::connect(g, pn, 0, cf, 2, error) && sg::connect(g, cf, 3, b_emi, 0, error));
        }
    }
    std::vector<std::string> mat_issues;
    const std::uint32_t m_leaf = rn::add_graph_material(renderer.materials(), renderer.textures(), (tag + "/leaf"), g, (tag + "/leaf"), sg::default_material(g, (tag + "/leaf"), (tag + "/leaf")), {}, sg::GenerateOptions{}, mat_issues);
    JAGE_CHECK(m_leaf != 0xFFFFFFFFu);

    rn::ImpostorCapturePart gp;
    gp.mesh = tree.mesh;
    gp.material = m_leaf;
    gp.double_sided = true;
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128; bake.supersample = 2;
    a::ImpostorBlob blob;
    std::vector<std::string> cap_issues;
    JAGE_CHECK(renderer.capture_impostor(std::span<const rn::ImpostorCapturePart>(&gp, 1), bake, blob, error, &cap_issues));
    JAGE_CHECK(leaf ? std::fabs(blob.transmission_scale - 0.5f) < 0.03f && blob.translucency[1] < 0.0f : blob.transmission_scale > 0.7f);

    a::ImpostorBlob notrans_blob = blob;
    notrans_blob.transmission_scale = 0.0f;
    if (sky) {
        std::printf("    skylit: the share of the sky's light %.3f %.3f %.3f from side %.0f\n", static_cast<double>(blob.sky_share[0]), static_cast<double>(blob.sky_share[1]), static_cast<double>(blob.sky_share[2]), static_cast<double>(blob.sky_share[3]));
        JAGE_CHECK(std::fabs(blob.sky_share[0] - 0.5f) < 0.03f && std::fabs(blob.sky_share[1] - 1.0f) < 0.05f && std::fabs(blob.sky_share[2] - 0.4f) < 0.03f && blob.sky_share[3] < 0.0f);
    } else {
        JAGE_CHECK(blob.sky_share[3] == 0.0f);
    }
    const std::uint32_t mesh_h = renderer.meshes().add_primitive((tag + "/mesh"), tree.mesh);
    const std::uint32_t imp_trans = renderer.add_impostor((tag + "/impostor"), blob);
    const std::uint32_t imp_notrans = renderer.add_impostor((tag + "/impostor-off"), notrans_blob);
    JAGE_CHECK(imp_trans != 0xFFFFFFFFu && imp_notrans != 0xFFFFFFFFu);

    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    constexpr std::uint64_t kIds = 0x726301;
    const std::uint64_t kMeshId = sky ? kIds + 0x20 : leaf ? kIds + 0x10 : kIds, kMatId = kMeshId + 1;
    renderer.bind_mesh(kMeshId, mesh_h);
    renderer.bind_material(kMatId, m_leaf);
    rn::GpuMaterial bare;
    bare.sampler = renderer.textures().sampler();
    renderer.bind_mesh(kMeshId + 2, renderer.meshes().add_primitive(tag + "/wall", rn::make_cube(1)));
    renderer.bind_material(kMatId + 2, renderer.materials().add(tag + "/wall", bare, "Lit", false, false));
    rn::Impostor ic;
    ic.screen_fraction = 1.0f;
    ic.frames = 12;
    ic.frame_size = 128;

    auto render_world = [&](bool low_forms, std::uint32_t imp_mat, bool use_impostor, std::vector<std::uint8_t>& out, bool walled = false) {
        renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), imp_mat);
        jage::ecs::World world;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
        const jage::ecs::Entity obj = world.create(et);
        world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId;
        world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
        *world.get<rn::Impostor>(obj) = ic;
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = world.create(lt);
        // Sun behind the crown shining toward the camera at +Z so the crown is strongly backlit.
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-15, 180, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, sky ? 0.0f : 2.0f); l->shadows = walled;
        if (walled) {  // an unseen wall between the sun and the crown
            const jage::ecs::TypeId wt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity wall = world.create(wt);
            world.get<jage::scene::Transform>(wall)->position = {0, 3, -6}; world.get<jage::scene::Transform>(wall)->scale = {14, 14, 0.4f};
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(wall);
            mr->mesh.id = kMeshId + 2; mr->material.id = kMatId + 2; mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        }
        if (sky) {
            const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
            rn::Environment* e = world.get<rn::Environment>(world.create(env_types));
            e->ambient_mode = rn::AmbientMode::Trilight; e->ambient_sky_color = {0.9f, 0.9f, 0.9f, 1}; e->ambient_equator_color = {0.6f, 0.6f, 0.6f, 1}; e->ambient_ground_color = {0.3f, 0.3f, 0.3f, 1};
            e->ambient_intensity = 1.0f; e->reflection_intensity = 0.0f;
        }
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(ct);
        world.get<jage::scene::Transform>(cam)->position = {0, 2.5f, 13.0f};
        world.get<jage::scene::Transform>(cam)->rotation = look_rotation({0, 2.5f, 13.0f}, {0, 1.2f, 0});
        rn::Camera* cp = world.get<rn::Camera>(cam);
        cp->fov = 30.0f; cp->msaa = 1; cp->clear_flags = rn::CameraClearFlags::SolidColor; cp->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.impostors = use_impostor;
        rs.low_forms = low_forms;
        JAGE_CHECK(renderer.render_to_image(world, rs, out, error));
    };

    if (sky) {
        a::ImpostorBlob dark = blob;
        dark.sky_share[3] = 0.0f;
        const std::uint32_t imp_dark = renderer.add_impostor(tag + "/impostor-dark", dark);
        JAGE_CHECK(imp_dark != 0xFFFFFFFFu);
        for (const bool low : {false, true}) {
            std::vector<std::uint8_t> imp, mesh, off;
            render_world(low, imp_trans, true, imp);
            render_world(low, imp_trans, false, mesh);
            render_world(low, imp_dark, true, off);
            const auto light = [](const std::vector<std::uint8_t>& image) {
                double sum = 0.0;
                std::size_t n = 0;
                for (std::size_t o = 0; o + 3 < image.size(); o += 4) {
                    if (image[o] + image[o + 1] + image[o + 2] <= 6) continue;
                    sum += std::pow(static_cast<double>(image[o + 1]) / 255.0, 2.2);
                    ++n;
                }
                return n > 200 ? sum / static_cast<double>(n) : 0.0;
            };
            const double impostor = light(imp), whole = light(mesh), without = light(off);
            std::printf("    skylit (%s): mean light impostor %.4f mesh %.4f, without the share %.4f\n", low ? "low_forms" : "desktop", impostor, whole, without);
            JAGE_CHECK(whole > 0.0 && std::fabs(impostor - whole) <= 0.06 * whole && without < 0.75 * whole);
        }
        return;
    }
    for (const bool low : {false, true}) {
        std::vector<std::uint8_t> imp, mesh, off;
        render_world(low, imp_trans, true, imp);
        render_world(low, imp_trans, false, mesh);
        render_world(low, imp_notrans, true, off);
        std::uint32_t x0 = 128, y0 = 128, x1 = 0, y1 = 0;
        for (std::uint32_t y = 0; y < 128; ++y) for (std::uint32_t x = 0; x < 128; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * 128 + x) * 4;
            if (imp[o] + imp[o + 1] + imp[o + 2] > 6 || mesh[o] + mesh[o + 1] + mesh[o + 2] > 6) {
                x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
            }
        }
        double sum_diff = 0.0, sum_both = 0.0, sum_imp = 0.0, sum_mesh = 0.0, sum_off = 0.0;
        std::size_t n = 0, n_both = 0, n_cov = 0, ci = 0, cm = 0;
        for (std::uint32_t y = y0; y <= y1 && x0 <= x1; ++y) for (std::uint32_t x = x0; x <= x1; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * 128 + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) sum_diff += std::abs(static_cast<int>(imp[o + c]) - static_cast<int>(mesh[o + c]));
            n += 3;
            const bool hi = imp[o] + imp[o + 1] + imp[o + 2] > 6;
            const bool hm = mesh[o] + mesh[o + 1] + mesh[o + 2] > 6;
            if (hi) ++ci;
            if (hm) ++cm;
            if (hi && hm) {
                for (std::size_t c = 0; c < 3; ++c) sum_both += std::abs(static_cast<int>(imp[o + c]) - static_cast<int>(mesh[o + c]));
                sum_mesh += mesh[o + 1];
                n_both += 3;
            }
            if (imp[o + 1] > 10) { sum_imp += imp[o + 1]; sum_off += off[o + 1]; ++n_cov; }
        }
        const double mean = n > 0 ? sum_diff / static_cast<double>(n) : 255.0;
        const double both_mean = n_both > 0 ? sum_both / static_cast<double>(n_both) : 255.0;
        const double glow_gain = n_cov > 0 ? (sum_imp - sum_off) / static_cast<double>(n_cov) : 0.0;
        std::printf("    backlit (%s): box mean=%.2f interior mean=%.2f cov=%zu/%zu impG=%.1f meshG=%.1f offG=%.1f gain=+%.1f\n",
                    low ? "low_forms" : "desktop", mean, both_mean, ci, cm,
                    n_cov > 0 ? sum_imp / static_cast<double>(n_cov) : 0.0,
                    n_both > 0 ? sum_mesh / static_cast<double>(n_both / 3) : 0.0,
                    n_cov > 0 ? sum_off / static_cast<double>(n_cov) : 0.0, glow_gain);
        JAGE_CHECK(n_cov > 200 && mean <= 12.5 && glow_gain > 15.0);
        if (!leaf) continue;
        std::vector<std::uint8_t> dark, dark_off, dark_mesh;
        render_world(low, imp_trans, true, dark, true);
        render_world(low, imp_notrans, true, dark_off, true);
        render_world(low, imp_trans, false, dark_mesh, true);
        double sum_dark = 0.0;
        for (std::size_t o = 0; o < imp.size(); o += 4) if (imp[o + 1] > 10) sum_dark += static_cast<double>(dark[o + 1]) - static_cast<double>(dark_off[o + 1]);
        const double dark_gain = n_cov > 0 ? sum_dark / static_cast<double>(n_cov) : 0.0;
        const auto green = [](const std::vector<std::uint8_t>& image) { double sum = 0.0; for (std::size_t o = 1; o < image.size(); o += 4) sum += image[o]; return sum; };
        const double left = (green(dark_off) - green(dark_mesh)) / static_cast<double>(std::max<std::size_t>(n_cov, 1));
        std::printf("    behind a wall (%s): gain=+%.1f, %+.1f to the mesh\n", low ? "low_forms" : "desktop", dark_gain, left);
        JAGE_CHECK(dark_gain < 0.5 * glow_gain && left < 3.0);  // the scattered normals' light stops at the wall too
    }
}
JAGE_TEST(impostorgpu, a_backlit_crown_glows_as_its_mesh) { backlit_crown(false); }
// The same for a graph whose target lets light through leaves, and none behind a wall.
JAGE_TEST(impostorgpu, a_backlit_leaf_target_glows_as_its_mesh) { backlit_crown(true); }
// The indirect light a graph lets through its leaves stays in the impostor.
JAGE_TEST(impostorgpu, a_crown_under_the_sky_alone_keeps_the_light_through_its_leaves) { backlit_crown(false, true); }

// Past the AO pass max_distance, baked sky visibility keeps the crown interior shade; with AO off, visibility contributes nothing.
JAGE_TEST(impostorgpu, a_crown_past_the_occlusion_distance_keeps_its_interior_shade) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor visibility")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::AmbientOcclusionSettings ao;
    ao.temporal = false;
    ao.intensity = 1.5f;
    ao.max_distance = 12.0f;
    renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao));

    // A hollow box-like crown (roof + interior floor + walls) whose floor has low sky visibility v.
    a::ImpostorPart cavity;
    cavity.surface.base_color[0] = 0.55f; cavity.surface.base_color[1] = 0.55f; cavity.surface.base_color[2] = 0.55f;
    cavity.surface.smoothness = 0.1f;
    cavity.surface.double_sided = true;
    auto add_box = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
        const a::MeshPrimitive b = make_capture_box("p", x0, y0, z0, x1, y1, z1);
        const std::uint32_t base = static_cast<std::uint32_t>(cavity.mesh.positions.size());
        cavity.mesh.positions.insert(cavity.mesh.positions.end(), b.positions.begin(), b.positions.end());
        cavity.mesh.normals.insert(cavity.mesh.normals.end(), b.normals.begin(), b.normals.end());
        cavity.mesh.tangents.insert(cavity.mesh.tangents.end(), b.tangents.begin(), b.tangents.end());
        cavity.mesh.uv0.insert(cavity.mesh.uv0.end(), b.uv0.begin(), b.uv0.end());
        for (const std::uint32_t idx : b.indices) cavity.mesh.indices.push_back(base + idx);
    };
    add_box(-1.2f, 1.0f, -1.2f, 1.2f, 1.4f, 1.2f);   // wide roof overhanging interior
    add_box(-1.0f, -0.4f, -1.0f, 1.0f, 0.0f, 1.0f);  // recessed interior floor
    add_box(-1.2f, 0.0f, -1.2f, -0.9f, 1.0f, 1.2f);  // left wall
    add_box(0.9f, 0.0f, -1.2f, 1.2f, 1.0f, 1.2f);    // right wall
    add_box(-1.2f, 0.0f, -1.2f, 1.2f, 1.0f, -0.9f);  // back wall

    a::ImpostorSettings bake;
    bake.frames = 8; bake.frame_size = 64; bake.supersample = 2;
    a::ImpostorBlob blob;
    JAGE_CHECK(a::bake_impostor(std::span<const a::ImpostorPart>(&cavity, 1), bake, blob, error));
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("vis/mesh", cavity.mesh);
    rn::GpuMaterial mat;
    mat.base_color[0] = 0.55f; mat.base_color[1] = 0.55f; mat.base_color[2] = 0.55f; mat.smoothness = 0.1f;
    mat.sampler = renderer.textures().sampler();
    const std::uint32_t mat_h = renderer.materials().add("vis/mat", mat, "Lit", false, true);
    const std::uint32_t imp_h = renderer.add_impostor("vis/imp", blob, renderer.materials().record(mat_h));
    JAGE_CHECK(imp_h != 0xFFFFFFFFu);

    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    constexpr std::uint64_t kMeshId = 0x726311, kMatId = 0x726312;
    renderer.bind_mesh(kMeshId, mesh_h);
    renderer.bind_material(kMatId, mat_h);
    rn::Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 8; ic.frame_size = 64;
    renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), imp_h);

    auto mean_luma = [&](float dist, rn::AmbientOcclusionForm ao_form, bool use_impostor) {
        jage::ecs::World world;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
        const jage::ecs::Entity obj = world.create(et);
        world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId;
        world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
        *world.get<rn::Impostor>(obj) = ic;
        // Pure ambient sky light (no direct sun) so indirect occlusion/visibility governs brightness cleanly.
        const jage::ecs::TypeId envt[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity env = world.create(envt);
        rn::Environment* e = world.get<rn::Environment>(env);
        e->ambient_mode = rn::AmbientMode::Flat;
        e->ambient_sky_color = {1.0f, 1.0f, 1.0f, 1.0f};
        e->ambient_intensity = 1.2f;
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(ct);
        const jage::schema::Vec3 eye{0, 1.2f, dist};
        world.get<jage::scene::Transform>(cam)->position = eye;
        world.get<jage::scene::Transform>(cam)->rotation = look_rotation(eye, {0, 0.4f, 0});
        world.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.impostors = use_impostor;
        rs.ambient_occlusion = ao_form;
        std::vector<std::uint8_t> img;
        JAGE_CHECK(renderer.render_to_image(world, rs, img, error));
        double sum = 0.0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < img.size(); i += 4) {
            if (img[i] + img[i + 1] + img[i + 2] > 12) { sum += (img[i] + img[i + 1] + img[i + 2]) / 3.0; ++n; }
        }
        return n > 0 ? sum / static_cast<double>(n) : 0.0;
    };

    const double far_ao_on = mean_luma(22.0f, rn::AmbientOcclusionForm::Full, true);
    const double far_ao_off = mean_luma(22.0f, rn::AmbientOcclusionForm::Off, true);
    const double near_imp = mean_luma(7.5f, rn::AmbientOcclusionForm::Full, true);
    const double near_ao_off = mean_luma(7.5f, rn::AmbientOcclusionForm::Off, true);
    std::printf("    visibility ramp: far(22m) ao_on=%.2f vs ao_off=%.2f, near(7.5m) imp=%.2f vs off=%.2f\n", far_ao_on, far_ao_off, near_imp, near_ao_off);
    JAGE_CHECK(far_ao_off > 40.0 && far_ao_on + 5.0 < far_ao_off);
    JAGE_CHECK(near_imp > 30.0);
}

// A dark rock sitting on a bright sloped terrain blends its base along the slope in both full and colour modes, matching its mesh.
JAGE_TEST(impostorgpu, a_rock_on_a_slope_takes_the_ground_at_its_base_as_its_mesh) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor terrain base blend")) return;
    rn::Renderer renderer(*sh.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    namespace tr = jage::terrain;

    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 65; wt.base = -10.0; wt.quantum = 0.001; wt.layers = {"sand"};
    jage::scene::WorldGrid wg;
    wg.cell = 64.0; wg.count_x = 1; wg.count_z = 1;
    auto slope_fn = [](std::int64_t sx, std::int64_t sz, const void*) -> float {
        (void)sz;
        return 2.0f + 0.30f * static_cast<float>(sx - 32);
    };
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, slope_fn, nullptr, error));
    tiles.set_quads([](std::int64_t, std::int64_t, const void*) -> std::uint8_t { return 0; }, nullptr);
    tr::TerrainMaterial tmat;
    tr::TerrainLayer sand;
    sand.albedo.width = sand.albedo.height = 16;
    sand.albedo.format = a::PixelFormat::RGBA8;
    sand.albedo.srgb = true;
    sand.albedo.pixels.resize(16 * 16 * 4);
    for (std::size_t i = 0; i < sand.albedo.pixels.size(); i += 4) {
        sand.albedo.pixels[i] = 165; sand.albedo.pixels[i + 1] = 148; sand.albedo.pixels[i + 2] = 78; sand.albedo.pixels[i + 3] = 255;
    }
    sand.tile_x = sand.tile_z = 4.0f;
    sand.smoothness = 0.2f;
    tmat.layers.push_back(std::move(sand));
    tmat.compression = tr::LayerCompression::None;
    JAGE_CHECK(tr::bake_colour_map(tiles, tmat, 32, tmat.colour_map, error));
    auto terrain_r = tr::TerrainRenderer::create(renderer, tiles.terrain(), tiles.grid(), 4, tmat, error);
    JAGE_CHECK(terrain_r != nullptr);
    if (!terrain_r) return;
    tr::RenderTile tile0;
    JAGE_CHECK(tiles.bake(0, 0, tile0, error) && terrain_r->add(std::move(tile0), error));

    sg::Graph g = sg::new_graph("slope-rock", sg::TargetMaterial::Lit);
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color;
        c.hdr = true; c.value = {0.06f, 0.07f, 0.09f, 1.0f};
        c.id = "p0"; g.properties.push_back(c);
        std::string pn, pos, nrm, cf;
        json::Object o; o.emplace_back("property", json::Value("p0"));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(o)), pn, error));
        json::Object ps, ns; ps.emplace_back("space", json::Value("world")); ns.emplace_back("space", json::Value("world"));
        JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::add_node(g, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error));
        json::Object cf_s;
        cf_s.emplace_back("function", json::Value("RockBaseBlend"));
        cf_s.emplace_back("source_type", json::Value("string"));
        cf_s.emplace_back("body", json::Value(
            "float bw = sg_terrain_base_blend(PositionWS, NormalWS, 1.5, 1.0, 0.6, 0.5);\n"
            "SGTerrainAt tb = sg_terrain_surface_at_position(PositionWS, 2.0);\n"
            "Out = (bw > 1e-3 && tb.terrain > 0.5) ? lerp(BaseColor, tb.albedo, bw) : BaseColor;\n"
            "OutN = (bw > 1e-3 && tb.valid > 0.5) ? normalize(lerp(NormalWS, tb.normal_ws, bw)) : NormalWS;"));
        auto port = [](std::int64_t id, const char* name) { json::Object pt; pt.emplace_back("id", json::Value(id)); pt.emplace_back("name", json::Value(name)); pt.emplace_back("type", json::Value("vector3")); return json::Value(std::move(pt)); };
        json::Array ins, outs; ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS")); ins.push_back(port(2, "BaseColor")); outs.push_back(port(3, "Out")); outs.push_back(port(4, "OutN"));
        cf_s.emplace_back("inputs", json::Value(std::move(ins))); cf_s.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(cf_s)), cf, error));
        JAGE_CHECK(sg::set_target(g, "normal_space", json::Value("world"), error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        const std::string b_nrm = find_or_add_sg_block(g, "SurfaceDescription.NormalWS", error);
        JAGE_CHECK(sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, nrm, 0, cf, 1, error) && sg::connect(g, pn, 0, cf, 2, error) && sg::connect(g, cf, 3, b_base, 0, error) && sg::connect(g, cf, 4, b_nrm, 0, error));
    }
    std::vector<std::string> mat_issues;
    const std::uint32_t m_rock = rn::add_graph_material(renderer.materials(), renderer.textures(), "slope/rock", g, "slope/rock", sg::default_material(g, "slope/rock", "slope/rock"), {}, sg::GenerateOptions{}, mat_issues);
    JAGE_CHECK(m_rock != 0xFFFFFFFFu);

    const a::MeshPrimitive rock_mesh = make_capture_box("rock", -2.2f, -0.8f, -1.6f, 2.2f, 3.2f, 1.6f);
    rn::ImpostorCapturePart gp;
    gp.mesh = rock_mesh;
    gp.material = m_rock;
    a::ImpostorSettings bake;
    bake.frames = 8; bake.frame_size = 64; bake.supersample = 2;
    a::ImpostorBlob blob;
    JAGE_CHECK(renderer.capture_impostor(std::span<const rn::ImpostorCapturePart>(&gp, 1), bake, blob, error));
    JAGE_CHECK(std::fabs(blob.terrain_blend[0] - 1.5f) < 0.01f);

    const std::uint32_t mesh_h = renderer.meshes().add_primitive("slope/rock-mesh", rock_mesh);
    const std::uint32_t imp_h = renderer.add_impostor("slope/rock-imp", blob);
    JAGE_CHECK(imp_h != 0xFFFFFFFFu);
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    constexpr std::uint64_t kMeshId = 0x726321, kMatId = 0x726322;
    renderer.bind_mesh(kMeshId, mesh_h);
    renderer.bind_material(kMatId, m_rock);
    rn::Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 8; ic.frame_size = 64;
    renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), imp_h);

    auto render_rock = [&](rn::TerrainSample sample_mode, bool use_impostor, std::vector<std::uint8_t>& out) {
        jage::ecs::World world;
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
        const jage::ecs::Entity obj = world.create(et);
        world.get<jage::scene::Transform>(obj)->position = {32.0f, 2.0f, 32.0f};
        world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId;
        world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
        *world.get<rn::Impostor>(obj) = ic;
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = world.create(lt);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-60, 20, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 2.5f); l->shadows = false;
        const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(ct);
        const jage::schema::Vec3 eye{32.0f, 3.6f, 46.0f};
        world.get<jage::scene::Transform>(cam)->position = eye;
        world.get<jage::scene::Transform>(cam)->rotation = look_rotation(eye, {32.0f, 3.0f, 32.0f});
        world.get<rn::Camera>(cam)->clear_color = {0, 0, 0, 1};
        world.advance_tick();
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.impostors = use_impostor;
        rs.terrain = true;
        rs.terrain_sample = sample_mode;
        JAGE_CHECK(renderer.render_to_image(world, rs, out, error));
    };

    std::vector<std::uint8_t> imp_off;
    render_rock(rn::TerrainSample::Off, true, imp_off);
    for (const rn::TerrainSample mode : {rn::TerrainSample::Full, rn::TerrainSample::Colour}) {
        std::vector<std::uint8_t> imp, mesh;
        render_rock(mode, true, imp);
        render_rock(mode, false, mesh);
        // Inspect rock centre column: lower band (blended) vs upper band (pure rock) and right (+X uphill) vs left (-X downhill).
        auto band_r = [](const std::vector<std::uint8_t>& im, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
            double s = 0.0; std::size_t n = 0;
            for (std::uint32_t y = y0; y <= y1; ++y) for (std::uint32_t x = x0; x <= x1; ++x) { s += im[(y * 128 + x) * 4]; ++n; }
            return s / static_cast<double>(std::max<std::size_t>(n, 1));
        };
        const double base_imp = band_r(imp, 58, 70, 68, 74);
        const double top_imp = band_r(imp, 58, 70, 46, 52);
        const double base_off = band_r(imp_off, 58, 70, 68, 74);
        const double base_mesh = band_r(mesh, 58, 70, 68, 74);
        const double uphill_imp = band_r(imp, 72, 78, 60, 66);
        const double downhill_imp = band_r(imp, 50, 56, 60, 66);
        std::printf("    slope (%s): base imp=%.1f mesh=%.1f off=%.1f, top=%.1f, uphill(+X)=%.1f vs downhill(-X)=%.1f\n",
                    mode == rn::TerrainSample::Full ? "full" : "colour", base_imp, base_mesh, base_off, top_imp, uphill_imp, downhill_imp);
        JAGE_CHECK(base_imp > base_off + 25.0 && base_imp > top_imp + 25.0);
        JAGE_CHECK(base_imp < 245.0 && base_mesh < 245.0 && std::fabs(base_imp - base_mesh) < 16.0);
        JAGE_CHECK(uphill_imp > downhill_imp + 10.0);
    }
}

// The two registered test-scene probes renderer/impostor-capture and renderer/impostor-march run cleanly.
JAGE_TEST(impostorgpu, impostor_capture_and_march_probes_pass) {
    bool found_capture = false, found_march = false;
    for (const jage::core::Probe& pr : jage::core::probes()) {
        if (pr.subsystem != "renderer") continue;
        if (pr.name == "impostor-capture") {
            found_capture = true;
            const jage::core::ProbeRun r = jage::core::run_probe(pr);
            std::printf("    probe renderer/impostor-capture: %s (%.1f ms)\n", r.ok ? "pass" : "FAIL", static_cast<double>(r.ns) / 1e6);
            JAGE_CHECK(r.ok);
        } else if (pr.name == "impostor-march") {
            found_march = true;
            const jage::core::ProbeRun r = jage::core::run_probe(pr);
            std::printf("    probe renderer/impostor-march: %s (%.1f ms)\n", r.ok ? "pass" : "FAIL", static_cast<double>(r.ns) / 1e6);
            JAGE_CHECK(r.ok);
        }
    }
    JAGE_CHECK(found_capture && found_march);
}


namespace {

// Copies the depth-normals prepass linear eye depth (R32Float) into a readback buffer for depth accuracy tests.
class PrepassDepthReader final : public rn::RendererFeature {
public:
    explicit PrepassDepthReader(jage::rhi::Device& device) : device_(device) {}
    ~PrepassDepthReader() override { if (buffer_.valid()) device_.destroy(buffer_); }
    [[nodiscard]] std::string_view name() const noexcept override { return "impostor prepass depth reader"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingPrePasses; }
    [[nodiscard]] bool requires_depth_normals() const noexcept override { return true; }
    [[nodiscard]] bool requires_motion_depth() const noexcept override { return false; }
    [[nodiscard]] bool writes_camera_color() const noexcept override { return false; }
    void record(rn::FeatureFrame& frame) override {
        saw_depth = frame.prepass_depth.valid();
        if (!saw_depth) return;
        const std::uint32_t pitch = jage::rhi::texture_copy_pitch(frame.width * 4);
        const std::uint64_t need = static_cast<std::uint64_t>(pitch) * frame.height;
        if (buffer_.valid() && (frame.width != width_ || frame.height != height_)) {
            device_.destroy(buffer_);
            buffer_ = jage::rhi::BufferHandle{};
        }
        width_ = frame.width;
        height_ = frame.height;
        pitch_ = pitch;
        if (!buffer_.valid()) {
            jage::rhi::BufferDesc bd;
            bd.size = need;
            bd.memory = jage::rhi::MemoryKind::Readback;
            bd.usage = jage::rhi::BufferUsage::CopyDest;
            buffer_ = device_.create_buffer(bd);
        }
        jage::rendergraph::PassDesc p;
        p.name = "impostor-prepass-depth-readback";
        p.queue = jage::rhi::QueueType::Copy;
        p.reads = {jage::rendergraph::ResourceUse{frame.prepass_depth, jage::rendergraph::Access::CopySource}};
        p.side_effects = true;
        const jage::rendergraph::TextureId id = frame.prepass_depth;
        const jage::rhi::BufferHandle buf = buffer_;
        p.execute = [id, buf, pitch](jage::rendergraph::PassContext& ctx) {
            ctx.list.copy_texture_to_buffer(ctx.texture(id), jage::rhi::TextureRegion{}, buf, 0, pitch);
        };
        (void)frame.graph.add_pass(std::move(p));
    }
    [[nodiscard]] std::vector<float> pixels() {
        std::vector<float> out;
        device_.wait_idle();
        const auto* bytes = buffer_.valid() ? static_cast<const std::uint8_t*>(device_.map(buffer_)) : nullptr;
        if (bytes == nullptr) return out;
        out.resize(static_cast<std::size_t>(width_) * height_);
        for (std::uint32_t y = 0; y < height_; ++y)
            std::memcpy(out.data() + static_cast<std::size_t>(y) * width_, bytes + static_cast<std::size_t>(y) * pitch_, static_cast<std::size_t>(width_) * 4);
        device_.unmap(buffer_);
        return out;
    }
    bool saw_depth = false;

private:
    jage::rhi::Device& device_;
    jage::rhi::BufferHandle buffer_;
    std::uint32_t width_ = 0, height_ = 0, pitch_ = 0;
};

struct ScopedFeature {
    rn::Renderer& r;
    std::string_view n;
    ~ScopedFeature() { (void)r.remove_feature(n); }
};

struct ScopedFrameOverride {
    rn::Renderer& r;
    ~ScopedFrameOverride() { r.frame_override() = rn::FrameOverride{}; }
};

// A faceted boulder with two-tone surface pattern for continuous cross-boundary and depth-accuracy checks.
a::ImpostorPart make_faceted_boulder() {
    a::ImpostorPart part;
    part.mesh = rn::make_sphere(1.0f, 16, 12);
    for (std::size_t i = 0; i < part.mesh.positions.size(); ++i) {
        a::Vec3& p = part.mesh.positions[i];
        const float bumps = 1.0f + 0.14f * std::sin(p.x * 3.1f + p.y * 2.3f) + 0.10f * std::cos(p.z * 3.7f - p.y * 1.9f);
        p.x *= 1.15f * bumps;
        p.y = (p.y * 0.90f + 0.95f) * bumps;
        p.z *= 0.95f * bumps;
    }
    part.mesh.bounds_min = part.mesh.bounds_max = part.mesh.positions[0];
    for (const a::Vec3& v : part.mesh.positions) {
        part.mesh.bounds_min = {std::min(part.mesh.bounds_min.x, v.x), std::min(part.mesh.bounds_min.y, v.y), std::min(part.mesh.bounds_min.z, v.z)};
        part.mesh.bounds_max = {std::max(part.mesh.bounds_max.x, v.x), std::max(part.mesh.bounds_max.y, v.y), std::max(part.mesh.bounds_max.z, v.z)};
    }
    a::Image& img = part.surface.base_map;
    img.width = 16; img.height = 16; img.format = a::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(16 * 16 * 4);
    for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
        const std::size_t o = (static_cast<std::size_t>(y) * 16 + x) * 4;
        const bool band = ((x / 4 + y / 4) & 1u) == 0u;
        img.pixels[o] = band ? 168 : 118;
        img.pixels[o + 1] = band ? 156 : 108;
        img.pixels[o + 2] = band ? 138 : 96;
        img.pixels[o + 3] = 255;
    }
    part.surface.smoothness = 0.25f;
    part.surface.double_sided = false;
    return part;
}

}  // namespace

// Off-grid view between frames: marched impostor matches mesh silhouette, colour and written prepass depth within 1 atlas texel.
JAGE_TEST(impostorgpu, a_marched_impostor_holds_the_meshs_silhouette_between_frames) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor march")) return;
    rn::Renderer& renderer = *sh.renderer;
    auto reader = std::make_unique<PrepassDepthReader>(*sh.device);
    PrepassDepthReader* reader_ptr = reader.get();
    renderer.add_feature(std::move(reader));
    const ScopedFeature guard{renderer, reader_ptr->name()};

    {
        const a::ImpostorPart rock = make_faceted_boulder();
        a::ImpostorSettings bake;
        bake.frames = 12; bake.frame_size = 128;
        const float yaw = 37.0f * 0.01745329f;
        const jage::schema::Vec3 eye{std::sin(yaw) * 11.0f, 3.8f, std::cos(yaw) * 11.0f};
        std::string error;
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, "boulder-march", rock, bake, eye, {0, 1.0f, 0}, 1.0f, error));
        const Baked* baked = bake_once("boulder-march", rock, bake, error);
        JAGE_CHECK(baked != nullptr);
        const float atlas_texel = baked != nullptr ? (2.0f * baked->blob.radius / static_cast<float>(bake.frame_size)) : 0.025f;

        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.depth_normals_prepass = true;
        rs.impostor_march_steps = 12;
        std::vector<std::uint8_t> imp, mesh;
        JAGE_CHECK(renderer.render_to_image(world, rs, imp, error) && renderer.stats().impostors == 1 && reader_ptr->saw_depth);
        const std::vector<float> imp_d = reader_ptr->pixels();
        rs.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, rs, mesh, error) && renderer.stats().impostors == 0 && reader_ptr->saw_depth);
        const std::vector<float> mesh_d = reader_ptr->pixels();

        const std::size_t ci = covered(imp), cm = covered(mesh);
        const double cov_err = cm > 0 ? std::fabs(static_cast<double>(ci) - static_cast<double>(cm)) / static_cast<double>(cm) : 1.0;
        std::vector<float> errs;
        double col_sum = 0.0;
        std::size_t col_n = 0;
        for (std::uint32_t y = 1; y + 1 < 128; ++y) for (std::uint32_t x = 1; x + 1 < 128; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * 128 + x;
            const std::size_t o = idx * 4;
            const bool hi = imp[o] + imp[o + 1] + imp[o + 2] > 6;
            const bool hm = mesh[o] + mesh[o + 1] + mesh[o + 2] > 6;
            if (hi || hm) {
                for (std::size_t c = 0; c < 3; ++c) col_sum += static_cast<double>(std::abs(static_cast<int>(imp[o + c]) - static_cast<int>(mesh[o + c])));
                col_n += 3;
            }
            if (!hi || !hm) continue;
            bool interior = true;
            for (const std::size_t nb : {idx - 1, idx + 1, idx - 128, idx + 128}) {
                const std::size_t no = nb * 4;
                if (imp[no] + imp[no + 1] + imp[no + 2] <= 6 || mesh[no] + mesh[no + 1] + mesh[no + 2] <= 6) { interior = false; break; }
            }
            if (interior && imp_d[idx] > 0.1f && imp_d[idx] < 50.0f && mesh_d[idx] > 0.1f && mesh_d[idx] < 50.0f)
                errs.push_back(std::fabs(imp_d[idx] - mesh_d[idx]));
        }
        std::sort(errs.begin(), errs.end());
        const float median_d = errs.empty() ? 99.0f : errs[errs.size() / 2];
        const float p90_d = errs.empty() ? 99.0f : errs[(errs.size() * 9) / 10];
        const double col_mean = col_n > 0 ? col_sum / static_cast<double>(col_n) : 255.0;
        std::printf("    boulder between frames: cov %zu/%zu (%.1f%%) col=%.2f depth median=%.4fm p90=%.4fm (1 texel=%.4fm, n=%zu)\n",
                    ci, cm, cov_err * 100.0, col_mean, static_cast<double>(median_d), static_cast<double>(p90_d), static_cast<double>(atlas_texel), errs.size());
        JAGE_CHECK(cm > 400 && cov_err <= 0.05 && col_mean <= 8.0 && errs.size() > 300 && median_d <= atlas_texel && p90_d <= atlas_texel * 2.5f);
    }

    {
        const a::ImpostorPart tree = rn::make_impostor_tree();
        a::ImpostorSettings bake;
        bake.frames = 12; bake.frame_size = 128;
        const float yaw = 37.0f * 0.01745329f;
        const jage::schema::Vec3 eye{std::sin(yaw) * 13.0f, 3.6f, std::cos(yaw) * 13.0f};
        std::string error;
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, eye, {0, 1.2f, 0}, 1.0f, error));
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.depth_normals_prepass = true;
        rs.impostor_march_steps = 12;
        std::vector<std::uint8_t> imp, mesh;
        JAGE_CHECK(renderer.render_to_image(world, rs, imp, error) && renderer.stats().impostors == 1);
        rs.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, rs, mesh, error) && renderer.stats().impostors == 0);
        const std::size_t ci = covered(imp), cm = covered(mesh);
        const double cov_err = cm > 0 ? std::fabs(static_cast<double>(ci) - static_cast<double>(cm)) / static_cast<double>(cm) : 1.0;
        const Baked* baked = bake_once("tree", tree, bake, error);
        const double mean = box_difference(imp, mesh, 128), moved = baked != nullptr ? half_texel_difference(renderer, world, s.camera, rs, mesh, baked->blob.radius / static_cast<float>(bake.frame_size)) : 0;
        const std::vector<std::uint8_t> whole = averaged_mesh(renderer, world, rs);
        std::printf("    tree between frames: cov %zu/%zu (%.1f%%) box mean=%.2f, the mesh moved by half a texel %.2f\n", ci, cm, cov_err * 100.0, mean, moved);
        const double own = box_difference(imp, whole, 128), light = mean_level(imp) / mean_level(mesh) - 1;
        std::printf("      against the averaged mesh: impostor %.2f, mesh %.2f; mean level %.1f, the mesh's %.1f (%.1f %%)\n", own, box_difference(mesh, whole, 128), mean_level(imp), mean_level(mesh), light * 100);
        JAGE_CHECK(cm > 300 && cov_err <= 0.10 && own <= 10.75 && std::fabs(light) <= 0.04);
    }
}

// Sweeping the view across octahedral frame boundaries produces smooth consecutive frames with no jump at the midline.
JAGE_TEST(impostorgpu, no_step_when_the_view_crosses_a_frame_boundary) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor boundary")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart rock = make_faceted_boulder();
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128;
    std::string error;
    jage::ecs::World world;
    Single s;
    JAGE_CHECK(build_single(renderer, world, s, "boulder-march", rock, bake, {0, 3.2f, 11}, {0, 1.0f, 0}, 1.0f, error));

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128;
    rs.impostor_march_steps = 12;
    rs.impostor_blend = true;

    std::vector<std::uint8_t> prev;
    std::vector<double> deltas;
    for (int step = 0; step <= 24; ++step) {
        const float yaw = static_cast<float>(step) * 1.25f;
        const float rad = yaw * 0.01745329f;
        const jage::schema::Vec3 eye{std::sin(rad) * 11.0f, 3.2f, std::cos(rad) * 11.0f};
        world.get<jage::scene::Transform>(s.camera)->position = eye;
        world.get<jage::scene::Transform>(s.camera)->rotation = look_rotation(eye, {0, 1.0f, 0});
        world.advance_tick();
        std::vector<std::uint8_t> cur;
        JAGE_CHECK(renderer.render_to_image(world, rs, cur, error) && renderer.stats().impostors == 1);
        if (!prev.empty()) {
            double sd = 0.0;
            std::size_t n = 0;
            for (std::size_t i = 0; i + 3 < cur.size(); i += 4) {
                if (cur[i] + cur[i + 1] + cur[i + 2] > 6 || prev[i] + prev[i + 1] + prev[i + 2] > 6) {
                    for (std::size_t c = 0; c < 3; ++c) sd += static_cast<double>(std::abs(static_cast<int>(cur[i + c]) - static_cast<int>(prev[i + c])));
                    n += 3;
                }
            }
            deltas.push_back(n > 0 ? sd / static_cast<double>(n) : 255.0);
        }
        prev = std::move(cur);
    }
    std::vector<double> sorted = deltas;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const double max_d = sorted.back();
    std::printf("    yaw 0..30 (24 steps, crossing 3 frame boundaries): median=%.2f max=%.2f ratio=%.2f\n", median, max_d, max_d / std::max(median, 1e-6));
    JAGE_CHECK(median > 0.2 && max_d < 8.0 && max_d <= 2.5 * std::max(median, 1.0));
}

// Forward-opaque prepass depth reuse equals marched forward with two overlapping impostors and a foreground mesh in front of one.
JAGE_TEST(impostorgpu, forward_from_the_prepass_depth_equals_the_marched_forward) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor prepass reuse")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart tree = rn::make_impostor_tree();
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128;
    std::string error;
    jage::ecs::World world;
    Single s;
    JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, {0, 2.0f, 11.5f}, {0, 1.2f, 0}, 1.0f, error));
    world.get<jage::scene::Transform>(s.object)->position = {-0.45f, 0.0f, 1.6f};
    const jage::ecs::TypeId imp_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
    const jage::ecs::Entity far_tree = world.create(imp_types);
    world.get<jage::scene::Transform>(far_tree)->position = {0.35f, 0.0f, -1.8f};
    world.get<jage::scene::Transform>(far_tree)->rotation = rn::quat_from_euler_degrees(0.0f, 95.0f, 0.0f);
    world.get<rn::MeshRenderer>(far_tree)->mesh.id = s.mesh_id;
    world.get<rn::MeshRenderer>(far_tree)->material.id = s.material_id;
    world.get<rn::Impostor>(far_tree)->screen_fraction = 1.0f;

    static std::uint32_t red_mesh = 0, red_mat = 0xFFFFFFFFu;
    constexpr std::uint64_t kRedMeshId = 0x710F01, kRedMatId = 0x710F02;
    if (red_mesh == 0) {
        red_mesh = renderer.meshes().add_primitive("test/imp-prepass-red-cube", rn::make_cube(0.85f));
        rn::GpuMaterial rm;
        rm.base_color[0] = 0.92f; rm.base_color[1] = 0.06f; rm.base_color[2] = 0.06f; rm.smoothness = 0.2f;
        rm.sampler = renderer.textures().sampler();
        red_mat = renderer.materials().add("test/imp-prepass-red-mat", rm, "Lit", false, false);
        renderer.bind_mesh(kRedMeshId, red_mesh);
        renderer.bind_material(kRedMatId, red_mat);
    }
    const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity fg = world.create(mesh_types);
    world.get<jage::scene::Transform>(fg)->position = {-0.35f, 1.45f, 3.8f};
    world.get<rn::MeshRenderer>(fg)->mesh.id = kRedMeshId;
    world.get<rn::MeshRenderer>(fg)->material.id = kRedMatId;
    world.get<jage::scene::Transform>(s.sun)->rotation = rn::quat_from_euler_degrees(-30, 12, 0);
    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity env = world.create(env_types);
    rn::Environment* e = world.get<rn::Environment>(env);
    e->ambient_mode = rn::AmbientMode::Flat; e->ambient_sky_color = {0.35f, 0.35f, 0.35f, 1.0f}; e->ambient_intensity = 1.0f; e->reflection_intensity = 0.0f;
    world.advance_tick();

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128;
    rs.impostor_march_steps = 12;
    rs.depth_normals_prepass = true;
    std::vector<std::uint8_t> reuse_img, march_img;
    JAGE_CHECK(renderer.render_to_image(world, rs, reuse_img, error) && renderer.stats().impostors == 2 && renderer.stats().impostor_prepass_reuse_draws > 0);
    rs.depth_normals_prepass = false;
    JAGE_CHECK(renderer.render_to_image(world, rs, march_img, error) && renderer.stats().impostors == 2 && renderer.stats().impostor_prepass_reuse_draws == 0);

    double sum = 0.0;
    std::size_t over4 = 0, red_march = 0, red_kept = 0, imp_px = 0;
    for (std::size_t i = 0; i + 3 < reuse_img.size(); i += 4) {
        int md = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            const int d = std::abs(static_cast<int>(reuse_img[i + c]) - static_cast<int>(march_img[i + c]));
            sum += static_cast<double>(d);
            md = std::max(md, d);
        }
        if (md > 4) ++over4;
        if (march_img[i] > 180 && static_cast<int>(march_img[i]) - static_cast<int>(march_img[i + 1]) > 80 && static_cast<int>(march_img[i]) - static_cast<int>(march_img[i + 2]) > 80) {
            ++red_march;
            if (reuse_img[i] > 180 && static_cast<int>(reuse_img[i]) - static_cast<int>(reuse_img[i + 1]) > 80 && static_cast<int>(reuse_img[i]) - static_cast<int>(reuse_img[i + 2]) > 80) ++red_kept;
        }
        if (march_img[i + 1] > march_img[i] + 15) ++imp_px;
    }
    const double mean = sum / static_cast<double>(128 * 128 * 3);
    std::printf("    prepass reuse vs marched forward: mean=%.3f over4=%zu red_kept=%zu/%zu imp_px=%zu\n", mean, over4, red_kept, red_march, imp_px);
    JAGE_CHECK(red_march > 40 && red_kept == red_march && imp_px > 400 && mean < 1.0 && over4 < 40);
}

// Marched impostor shadow caster matches mesh shadow atlas texels and ground shadow pixels at an off-grid sun angle.
JAGE_TEST(impostorgpu, a_marched_caster_shadows_as_its_mesh) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor shadow march")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart tree = rn::make_impostor_tree();
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128;
    std::string error;
    jage::ecs::World world;
    Single s;
    JAGE_CHECK(build_single(renderer, world, s, "tree", tree, bake, {3.5f, 7.0f, 9.5f}, {0.0f, 0.3f, -1.2f}, 1.0f, error));
    world.get<jage::scene::Transform>(s.sun)->rotation = rn::quat_from_euler_degrees(-34, 28, 0);
    world.get<rn::Light>(s.sun)->shadows = true;
    static std::uint32_t ground_mesh = 0, ground_mat = 0xFFFFFFFFu;
    constexpr std::uint64_t kGndMeshId = 0x710F03, kGndMatId = 0x710F04;
    if (ground_mesh == 0) {
        ground_mesh = renderer.meshes().add_primitive("test/imp-shadow-ground", rn::make_plane(30.0f, 4));
        rn::GpuMaterial gm;
        gm.base_color[0] = 0.65f; gm.base_color[1] = 0.65f; gm.base_color[2] = 0.65f; gm.smoothness = 0.1f;
        gm.sampler = renderer.textures().sampler();
        ground_mat = renderer.materials().add("test/imp-shadow-ground-mat", gm, "Lit", false, false);
        renderer.bind_mesh(kGndMeshId, ground_mesh);
        renderer.bind_material(kGndMatId, ground_mat);
    }
    const jage::ecs::TypeId gt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity gnd = world.create(gt);
    world.get<rn::MeshRenderer>(gnd)->mesh.id = kGndMeshId;
    world.get<rn::MeshRenderer>(gnd)->material.id = kGndMatId;
    world.get<rn::MeshRenderer>(gnd)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity env = world.create(env_types);
    rn::Environment* e = world.get<rn::Environment>(env);
    e->ambient_mode = rn::AmbientMode::Flat; e->ambient_sky_color = {0.12f, 0.12f, 0.12f, 1.0f}; e->ambient_intensity = 1.0f; e->reflection_intensity = 0.0f;
    world.advance_tick();

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128;
    rs.shadow_levels = 1;
    rs.shadow_distance = 32;
    rs.impostor_march_steps = 12;

    std::vector<std::uint8_t> imp_img, mesh_img, noshad_img;
    std::vector<float> atlas, idle;
    std::uint32_t atlas_size = 0;
    auto count_shadow_atlas = [&]() { std::size_t n = 0; for (std::size_t i = 0; i < atlas.size(); ++i) if (atlas[i] < 1.0f && atlas[i] != idle[i]) ++n; return n; };

    // the atlas without this tree: what tests before it left there does not count
    world.get<rn::MeshRenderer>(s.object)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error) && renderer.read_shadow_atlas(idle, atlas_size));
    world.get<rn::MeshRenderer>(s.object)->shadow_casting_mode = rn::ShadowCastingMode::On;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error) && renderer.stats().impostor_shadow_draws == 1 && renderer.read_shadow_atlas(atlas, atlas_size));
    const std::size_t imp_atlas = count_shadow_atlas();
    const std::vector<float> imp_depth = atlas;
    rs.impostors = false;
    JAGE_CHECK(renderer.render_to_image(world, rs, mesh_img, error) && renderer.read_shadow_atlas(atlas, atlas_size));
    const std::size_t mesh_atlas = count_shadow_atlas();
    double lag = 0.0, spread = 0.0;
    std::size_t both = 0;
    for (std::size_t i = 0; i < atlas.size() && i < imp_depth.size() && i < idle.size(); ++i) {
        if (atlas[i] >= 1.0f || imp_depth[i] >= 1.0f || (atlas[i] == idle[i] && imp_depth[i] == idle[i])) continue;
        lag += static_cast<double>(atlas[i]) - static_cast<double>(imp_depth[i]);
        spread += std::fabs(static_cast<double>(atlas[i]) - static_cast<double>(imp_depth[i]));
        ++both;
    }
    lag /= static_cast<double>(std::max<std::size_t>(both, 1));
    spread /= static_cast<double>(std::max<std::size_t>(both, 1));
    rs.shadows = false;
    JAGE_CHECK(renderer.render_to_image(world, rs, noshad_img, error));

    std::size_t imp_gnd = 0, mesh_gnd = 0, overlap_gnd = 0;
    for (std::size_t i = 0; i + 3 < imp_img.size(); i += 4) {
        const bool is_ground = noshad_img[i] > 50 && std::abs(static_cast<int>(noshad_img[i]) - static_cast<int>(noshad_img[i + 1])) < 10 &&
                               std::abs(static_cast<int>(noshad_img[i]) - static_cast<int>(noshad_img[i + 2])) < 10;
        if (!is_ground) continue;
        const bool si = static_cast<int>(noshad_img[i]) - static_cast<int>(imp_img[i]) > 20;
        const bool sm = static_cast<int>(noshad_img[i]) - static_cast<int>(mesh_img[i]) > 20;
        if (si) ++imp_gnd;
        if (sm) ++mesh_gnd;
        if (si && sm) ++overlap_gnd;
    }
    const double atlas_err = mesh_atlas > 0 ? std::fabs(static_cast<double>(imp_atlas) - static_cast<double>(mesh_atlas)) / static_cast<double>(mesh_atlas) : 1.0;
    const double gnd_err = mesh_gnd > 0 ? std::fabs(static_cast<double>(imp_gnd) - static_cast<double>(mesh_gnd)) / static_cast<double>(mesh_gnd) : 1.0;
    const double iou = (imp_gnd + mesh_gnd - overlap_gnd) > 0 ? static_cast<double>(overlap_gnd) / static_cast<double>(imp_gnd + mesh_gnd - overlap_gnd) : 0.0;
    std::printf("    stored depth: mesh minus impostor mean %.6f, mean distance %.6f over %zu texels\n", lag, spread, both);
    std::printf("    marched shadow: atlas %zu/%zu (%.1f%%) ground %zu/%zu (%.1f%%, IoU=%.2f)\n",
                imp_atlas, mesh_atlas, atlas_err * 100.0, imp_gnd, mesh_gnd, gnd_err * 100.0, iou);
    JAGE_CHECK(both > 200 && std::fabs(lag) < 0.0005);  // 0.0010 without the slope bias a mesh caster gets
    JAGE_CHECK(mesh_atlas > 100 && atlas_err <= 0.20 && mesh_gnd > 80 && gnd_err <= 0.25 && iou >= 0.70);
}

// A swaying impostor at maximum lean stays unclipped inside its grown quad and shifts with the swaying Lit mesh, near and from above.
JAGE_TEST(impostorgpu, a_swaying_impostor_keeps_its_silhouette_and_depth_inside_the_quad) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor wind")) return;
    rn::Renderer& renderer = *sh.renderer;
    const ScopedFrameOverride wind_guard{renderer};
    auto reader = std::make_unique<PrepassDepthReader>(*sh.device);
    PrepassDepthReader* reader_ptr = reader.get();
    renderer.add_feature(std::move(reader));
    const ScopedFeature depth_guard{renderer, reader_ptr->name()};

    a::ImpostorPart tree = rn::make_impostor_tree();
    tree.surface.wind[0] = 0.75f; tree.surface.wind[1] = 0.7f; tree.surface.wind[2] = 2.3f;
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128;

    rn::FrameOverride& ov = renderer.frame_override();
    ov.wind = true;
    ov.wind_velocity[0] = 30.0f; ov.wind_velocity[1] = 0.0f; ov.wind_velocity[2] = 0.0f;

    struct View { const char* name; jage::schema::Vec3 eye; };
    const View views[] = {{"near", {0.0f, 1.5f, 9.0f}}, {"above", {0.0f, 8.5f, 4.5f}}};
    for (const View& vw : views) {
        std::string error;
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, "tree-wind", tree, bake, vw.eye, {0.0f, 1.2f, 0.0f}, 1.0f, error));
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        rs.depth_normals_prepass = true;
        rs.impostor_march_steps = 12;
        rs.time_seconds = 0.357;

        std::vector<std::uint8_t> imp_sway, imp_rest, mesh_sway;
        rs.impostor_wind = true; rs.impostors = true;
        JAGE_CHECK(renderer.render_to_image(world, rs, imp_sway, error) && renderer.stats().impostors == 1 && reader_ptr->saw_depth);
        const std::vector<float> sway_depth = reader_ptr->pixels();
        rs.impostor_wind = false;
        JAGE_CHECK(renderer.render_to_image(world, rs, imp_rest, error) && renderer.stats().impostors == 1);
        rs.impostor_wind = true; rs.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, rs, mesh_sway, error) && renderer.stats().impostors == 0);

        auto crown_stats = [](const std::vector<std::uint8_t>& im) {
            double sx = 0.0; std::size_t n = 0; std::uint32_t max_x = 0;
            for (std::uint32_t y = 0; y < 128; ++y) for (std::uint32_t x = 0; x < 128; ++x) {
                const std::size_t o = (static_cast<std::size_t>(y) * 128 + x) * 4;
                if (im[o + 1] > im[o] + 10 && im[o + 1] > im[o + 2] + 10) { sx += static_cast<double>(x); ++n; max_x = std::max(max_x, x); }
            }
            return std::tuple<double, std::size_t, std::uint32_t>{n > 0 ? sx / static_cast<double>(n) : 0.0, n, max_x};
        };
        const auto [ix_sway, in_sway, imax_sway] = crown_stats(imp_sway);
        const auto [ix_rest, in_rest, imax_rest] = crown_stats(imp_rest);
        const auto [mx_sway, mn_sway, mmax_sway] = crown_stats(mesh_sway);
        const double imp_shift = ix_sway - ix_rest;
        const double mesh_shift = mx_sway - ix_rest;
        const double cov_ratio = in_rest > 0 ? static_cast<double>(in_sway) / static_cast<double>(in_rest) : 0.0;
        std::size_t bad_depth = 0;
        for (std::size_t idx = 0; idx < 128 * 128; ++idx) {
            const std::size_t o = idx * 4;
            if (imp_sway[o + 1] > imp_sway[o] + 10 && !(sway_depth[idx] > 1.0f && sway_depth[idx] < 30.0f)) ++bad_depth;
        }
        std::printf("    wind (%s): imp_shift=+%.2fpx mesh_shift=+%.2fpx cov=%zu/%zu(%.2f) max_x=%u/%u bad_depth=%zu\n",
                    vw.name, imp_shift, mesh_shift, in_sway, in_rest, cov_ratio, imax_sway, mmax_sway, bad_depth);
        JAGE_CHECK(in_rest > 300 && imp_shift > 3.0 && mesh_shift > 3.0 && std::fabs(imp_shift - mesh_shift) <= std::max(2.5, 0.35 * std::fabs(mesh_shift)));
        JAGE_CHECK(cov_ratio >= 0.85 && cov_ratio <= 1.15 && imax_sway < 126 && bad_depth == 0);
    }
}

// Stepping across the mesh-to-impostor cross-fade band holds the silhouette mean luminance smoothly between mesh and impostor.
JAGE_TEST(impostorgpu, the_cross_fade_band_holds_the_mean_at_every_fade) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor cross-fade")) return;
    rn::Renderer& renderer = *sh.renderer;
    const a::ImpostorPart rock = make_faceted_boulder();
    a::ImpostorSettings bake;
    bake.frames = 12; bake.frame_size = 128;
    std::string error;
    jage::ecs::World world;
    Single s;
    JAGE_CHECK(build_single(renderer, world, s, "boulder-march", rock, bake, {0, 2.5f, 18.0f}, {0, 1.0f, 0}, 0.22f, error));
    world.get<rn::MeshRenderer>(s.object)->lod_fade_width = 0.5f;
    world.get<rn::Impostor>(s.object)->screen_fraction = 0.22f;

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128;
    rs.impostor_march_steps = 12;
    rs.lod_cross_fade = true;
    rs.impostor_cross_fade = true;

    auto mean_luma = [](const std::vector<std::uint8_t>& im) {
        double sum = 0.0; std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < im.size(); i += 4) {
            if (im[i] + im[i + 1] + im[i + 2] <= 6) continue;
            sum += static_cast<double>(im[i]) + static_cast<double>(im[i + 1]) + static_cast<double>(im[i + 2]);
            n += 3;
        }
        return n > 0 ? sum / static_cast<double>(n) : 0.0;
    };

    std::size_t fading_steps = 0;
    for (const float dist : {11.0f, 14.0f, 15.5f, 17.0f, 18.5f, 20.0f, 24.0f}) {
        const jage::schema::Vec3 eye{0.0f, 2.4f, dist};
        world.get<jage::scene::Transform>(s.camera)->position = eye;
        world.get<jage::scene::Transform>(s.camera)->rotation = look_rotation(eye, {0, 1.0f, 0});
        world.get<rn::Impostor>(s.object)->screen_fraction = 0.22f;
        world.advance_tick();
        std::vector<std::uint8_t> fade_img, mesh_img, imp_img;
        rs.impostors = true;
        JAGE_CHECK(renderer.render_to_image(world, rs, fade_img, error));
        const std::uint32_t fading = renderer.stats().lod_fading;
        if (fading > 0) ++fading_steps;
        rs.impostors = false;
        JAGE_CHECK(renderer.render_to_image(world, rs, mesh_img, error));
        rs.impostors = true;
        world.get<rn::Impostor>(s.object)->screen_fraction = 1.0f;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error));
        const double mf = mean_luma(fade_img), mm = mean_luma(mesh_img), mi = mean_luma(imp_img);
        const double lo = std::min(mm, mi) - 5.0, hi = std::max(mm, mi) + 5.0;
        std::printf("    cross-fade d=%.1fm (fading=%u): fade=%.2f mesh=%.2f imp=%.2f\n", static_cast<double>(dist), fading, mf, mm, mi);
        JAGE_CHECK(mf >= lo && mf <= hi && std::fabs(mm - mi) <= 5.0);
    }
    JAGE_CHECK(fading_steps >= 3);
}


// A specular-workflow graph with F0 = 0 and Receive Shadows off matches its impostor under a bright blue environment and a shadow caster.
JAGE_TEST(impostorgpu, a_specular_graph_with_low_f0_and_receive_shadows_off_matches_its_impostor) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor specular f0")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    const jage::test::TempDir dir_tmp("impostor-spec-f0", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorSpecF0", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::create_directories(p::join(dir, "assets/graphs")) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(dir, std::string("assets/models/") + f), bytes));
    }

    sg::Graph g = sg::new_graph("spec-zero", sg::TargetMaterial::Lit);
    JAGE_CHECK(sg::set_target(g, "workflow", json::Value("specular"), error));
    JAGE_CHECK(sg::set_target(g, "receive_shadows", json::Value(false), error));
    {
        sg::Property c; c.name = "Col"; c.reference = "_Col"; c.type = sg::PropertyType::Color;
        c.value = {0.10f, 0.16f, 0.05f, 1.0f}; c.id = "p0"; g.properties.push_back(c);
        sg::Property sp; sp.name = "Spec"; sp.reference = "_Spec"; sp.type = sg::PropertyType::Vector3;
        sp.value = {0.0f, 0.0f, 0.0f, 0.0f}; sp.id = "p1"; g.properties.push_back(sp);
        sg::Property sm; sm.name = "Smooth"; sm.reference = "_Smooth"; sm.type = sg::PropertyType::Float;
        sm.value[0] = 0.2f; sm.id = "p2"; g.properties.push_back(sm);
        std::string n0, n1, n2;
        json::Object o0, o1, o2;
        o0.emplace_back("property", json::Value("p0"));
        o1.emplace_back("property", json::Value("p1"));
        o2.emplace_back("property", json::Value("p2"));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(o0)), n0, error) &&
                   sg::add_node(g, "Property", 0, 0, json::Value(std::move(o1)), n1, error) &&
                   sg::add_node(g, "Property", 0, 0, json::Value(std::move(o2)), n2, error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        const std::string b_spec = find_or_add_sg_block(g, "SurfaceDescription.Specular", error);
        const std::string b_smooth = find_or_add_sg_block(g, "SurfaceDescription.Smoothness", error);
        JAGE_CHECK(sg::connect(g, n0, 0, b_base, 0, error) && sg::connect(g, n1, 0, b_spec, 0, error) && sg::connect(g, n2, 0, b_smooth, 0, error));
    }
    JAGE_CHECK(p::write_text(p::join(dir, "assets/graphs/spec_zero.shadergraph.json"), g.write() + "\n"));
    const json::Value mat_val = sg::default_material(g, "graphs/spec_zero.shadergraph.json", "spec_zero");
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/spec_zero.material.json"), json::write(mat_val) + "\n"));

    std::string mesh_id, mat_id;
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    for (const a::AssetRecord& r : db.records()) {
        for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh_id = sub.id.str();
        if (r.path == "materials/spec_zero.material.json") mat_id = r.id.str();
    }
    JAGE_CHECK(db.save() && !mesh_id.empty() && !mat_id.empty());
    if (mesh_id.empty() || mat_id.empty()) return;

    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    jage::scene::Entity& e = doc.create("SpecBox", {});
    json::Value tr, mr, imp;
    json::ParseError perr;
    JAGE_CHECK(json::parse(R"({ "position": [0, 0, 0] })", tr, perr));
    JAGE_CHECK(json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\" }", mr, perr));
    JAGE_CHECK(json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 1.0, "frames": 8, "frame_size": 64 })", imp, perr));
    e.components["Transform"] = tr; e.components["MeshRenderer"] = mr; e.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());

    jage::jobs::ScopedStart pool;
    std::vector<rn::ProjectImpostor> derived;
    const bool ok_d = rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", derived, error, rn::ImpostorDerivation{.need_raw_atlases = true, .renderer = &renderer});
    if (!ok_d) std::printf("    derive err: %s\n", error.c_str());
    JAGE_CHECK(ok_d && derived.size() == 1);
    if (derived.size() != 1) return;
    const bool recv_off = (derived[0].source.flags & rn::kReceiveShadowsOff) != 0u;
    std::printf("    specular f0=0 derived receive_shadows_off=%d\n", recv_off ? 1 : 0);
    JAGE_CHECK(recv_off);

    const a::ImpostorPart rock = make_faceted_boulder();
    std::vector<std::string> mi;
    const std::uint32_t m_graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "imp-spec-zero-mat", g, "spec_zero", mat_val, {}, sg::GenerateOptions{}, mi);
    JAGE_CHECK(m_graph != 0xFFFFFFFFu);
    rn::ImpostorCapturePart cp; cp.mesh = rock.mesh; cp.material = m_graph; cp.double_sided = false;
    a::ImpostorSettings bake; bake.frames = 12; bake.frame_size = 128;
    a::ImpostorBlob blob;
    std::vector<std::string> ci;
    JAGE_CHECK(renderer.capture_impostor(std::span<const rn::ImpostorCapturePart>(&cp, 1), bake, blob, error, &ci));
    a::ImpostorTextures enc;
    JAGE_CHECK(a::encode_impostor_textures(blob, "desktop", enc, error));
    const std::uint32_t m_imp = renderer.add_impostor("imp-spec-zero", blob, enc, &derived[0].source);
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("imp-spec-zero-mesh", rock.mesh);
    const std::uint32_t slab_h = renderer.meshes().add_primitive("imp-spec-zero-slab", rn::make_cube(6.0f));
    rn::GpuMaterial slab_mat; slab_mat.base_color[0] = 0.5f; slab_mat.base_color[1] = 0.5f; slab_mat.base_color[2] = 0.5f;
    const std::uint32_t m_slab = renderer.materials().add("imp-spec-zero-slab-mat", slab_mat, "Lit", false, false);
    JAGE_CHECK(m_imp != 0xFFFFFFFFu && mesh_h != 0 && slab_h != 0);

    constexpr std::uint64_t kMeshId = 0x771101, kMatId = 0x771102, kSlabMeshId = 0x771103, kSlabMatId = 0x771104;
    rn::Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 12; ic.frame_size = 128;
    renderer.bind_mesh(kMeshId, mesh_h); renderer.bind_material(kMatId, m_graph);
    renderer.bind_mesh(kSlabMeshId, slab_h); renderer.bind_material(kSlabMatId, m_slab);
    renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), m_imp);

    jage::ecs::World world;
    const jage::ecs::TypeId obj_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
    const jage::ecs::Entity obj = world.create(obj_t);
    world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId; world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
    *world.get<rn::Impostor>(obj) = ic;
    const jage::ecs::TypeId slab_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity slab = world.create(slab_t);
    world.get<jage::scene::Transform>(slab)->position = {0.0f, 8.0f, 0.0f};
    world.get<jage::scene::Transform>(slab)->scale = {1.0f, 0.05f, 1.0f};
    world.get<rn::MeshRenderer>(slab)->mesh.id = kSlabMeshId; world.get<rn::MeshRenderer>(slab)->material.id = kSlabMatId;
    const jage::ecs::TypeId sun_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = world.create(sun_t);
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-80, 0, 0);
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional; rn::set_reference_intensity(*world.get<rn::Light>(sun), 2.5f); world.get<rn::Light>(sun)->shadows = true;
    const jage::ecs::TypeId env_t[] = {jage::ecs::type_id<rn::Environment>()};
    const jage::ecs::Entity env = world.create(env_t);
    rn::Environment* ev = world.get<rn::Environment>(env);
    ev->ambient_mode = rn::AmbientMode::Flat; ev->ambient_sky_color = {0.10f, 0.14f, 0.18f, 1.0f}; ev->ambient_intensity = 1.0f;
    ev->reflection_intensity = 2.0f;
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_t);
    const jage::schema::Vec3 eye{0.0f, 1.2f, 9.0f};
    world.get<jage::scene::Transform>(cam)->position = eye;
    world.get<jage::scene::Transform>(cam)->rotation = look_rotation(eye, {0, 0.7f, 0});
    world.get<rn::Camera>(cam)->fov = 35; world.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    world.get<rn::Camera>(cam)->clear_color = {0.35f, 0.60f, 1.0f, 1.0f};
    world.advance_tick();

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128; rs.impostor_march_steps = 12;
    std::vector<std::uint8_t> mesh_img, imp_img;
    rs.impostors = false; JAGE_CHECK(renderer.render_to_image(world, rs, mesh_img, error));
    rs.impostors = true; JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error) && renderer.stats().impostors == 1);

    const std::uint8_t bg_r = mesh_img[0], bg_g = mesh_img[1], bg_b = mesh_img[2];
    auto is_bg = [&](const std::vector<std::uint8_t>& im, std::size_t i) {
        return std::abs(static_cast<int>(im[i]) - static_cast<int>(bg_r)) <= 3 &&
               std::abs(static_cast<int>(im[i + 1]) - static_cast<int>(bg_g)) <= 3 &&
               std::abs(static_cast<int>(im[i + 2]) - static_cast<int>(bg_b)) <= 3;
    };
    double m_in[3] = {}, i_in[3] = {};
    std::size_t nin = 0;
    for (int y = 1; y < 127; ++y) for (int x = 1; x < 127; ++x) {
        const std::size_t idx = static_cast<std::size_t>((y * 128 + x) * 4);
        bool all_ok = !is_bg(mesh_img, idx) && !is_bg(imp_img, idx);
        for (int dy = -1; dy <= 1 && all_ok; ++dy) for (int dx = -1; dx <= 1 && all_ok; ++dx) {
            const std::size_t j = static_cast<std::size_t>(((y + dy) * 128 + (x + dx)) * 4);
            if (is_bg(mesh_img, j) || is_bg(imp_img, j)) all_ok = false;
        }
        if (all_ok) {
            for (std::size_t c = 0; c < 3; ++c) {
                m_in[c] += static_cast<double>(mesh_img[idx + c]);
                i_in[c] += static_cast<double>(imp_img[idx + c]);
            }
            ++nin;
        }
    }
    const double mr_avg = nin ? m_in[0] / static_cast<double>(nin) : 0.0;
    const double mg_avg = nin ? m_in[1] / static_cast<double>(nin) : 0.0;
    const double mb_avg = nin ? m_in[2] / static_cast<double>(nin) : 0.0;
    const double ir_avg = nin ? i_in[0] / static_cast<double>(nin) : 0.0;
    const double ig_avg = nin ? i_in[1] / static_cast<double>(nin) : 0.0;
    const double ib_avg = nin ? i_in[2] / static_cast<double>(nin) : 0.0;
    std::printf("    specular f0=0 + no-shadow (%zu px): mesh=(%.2f,%.2f,%.2f) imp=(%.2f,%.2f,%.2f) delta=(%+.2f,%+.2f,%+.2f)\n",
                nin, mr_avg, mg_avg, mb_avg, ir_avg, ig_avg, ib_avg, ir_avg - mr_avg, ig_avg - mg_avg, ib_avg - mb_avg);
    JAGE_CHECK(nin > 1000 && std::fabs(blob.specular_f0[0]) < 1e-4f && std::fabs(blob.specular_f0[1]) < 1e-4f && std::fabs(blob.specular_f0[2]) < 1e-4f);
    JAGE_CHECK(std::fabs(ir_avg - mr_avg) <= 2.0 && std::fabs(ig_avg - mg_avg) <= 2.0 && std::fabs(ib_avg - mb_avg) <= 2.0);
}

// Overlapping layered fronds viewed midway between frames keep closed coverage without march pinholes.
JAGE_TEST(impostorgpu, layered_fronds_keep_closed_coverage_under_march) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor layered fronds")) return;
    rn::Renderer& renderer = *sh.renderer;

    a::ImpostorPart fronds;
    fronds.mesh.name = "layered-fronds";
    auto add_quad = [&](float cx, float cy, float cz, float hw, float hh, float tilt) {
        const std::uint32_t base = static_cast<std::uint32_t>(fronds.mesh.positions.size());
        const float cs = std::cos(tilt), sn = std::sin(tilt);
        const float pts[4][2] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
        for (int k = 0; k < 4; ++k) {
            const float x = cx + pts[k][0] * cs;
            const float z = cz + pts[k][0] * sn;
            const float y = cy + pts[k][1];
            fronds.mesh.positions.push_back({x, y, z});
            fronds.mesh.normals.push_back({-sn, 0.25f, cs});
            fronds.mesh.uv0.push_back({k == 1 || k == 2 ? 1.0f : 0.0f, k >= 2 ? 1.0f : 0.0f});
        }
        const std::uint32_t idx[6] = {base, base + 1, base + 2, base, base + 2, base + 3};
        fronds.mesh.indices.insert(fronds.mesh.indices.end(), idx, idx + 6);
    };
    // Closed back canopy + 5 narrow overlapping foreground fronds separated by ~1.3m along Z (like palm frond skirts).
    add_quad(0.0f, 1.2f, -0.75f, 1.35f, 1.05f, 0.0f);
    for (int f = -2; f <= 2; ++f) {
        add_quad(static_cast<float>(f) * 0.42f, 1.25f + (f & 1 ? 0.10f : -0.10f), 0.72f, 0.14f, 0.88f, 0.15f * static_cast<float>(f));
    }
    fronds.surface.base_color[0] = 0.16f; fronds.surface.base_color[1] = 0.42f; fronds.surface.base_color[2] = 0.12f;
    fronds.surface.smoothness = 0.15f;
    fronds.surface.double_sided = true;

    a::ImpostorSettings bake; bake.frames = 8; bake.frame_size = 128;
    std::string error;
    jage::ecs::World world;
    Single s;
    JAGE_CHECK(build_single(renderer, world, s, "layered-fronds", fronds, bake, {2.8f, 2.1f, 7.6f}, {0.0f, 1.2f, 0.0f}, 1.0f, error));

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128;
    rs.impostor_march_steps = 12;
    std::vector<std::uint8_t> mesh_img, imp_img;
    rs.impostors = false; JAGE_CHECK(renderer.render_to_image(world, rs, mesh_img, error));
    rs.impostors = true; JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error) && renderer.stats().impostors == 1);

    std::size_t mesh_cov = 0, holes = 0;
    for (std::size_t i = 0; i + 3 < mesh_img.size(); i += 4) {
        const bool m = mesh_img[i] + mesh_img[i + 1] + mesh_img[i + 2] > 12;
        const bool im = imp_img[i] + imp_img[i + 1] + imp_img[i + 2] > 12;
        if (m) { ++mesh_cov; if (!im) ++holes; }
    }
    const double hole_frac = mesh_cov > 0 ? static_cast<double>(holes) / static_cast<double>(mesh_cov) : 1.0;
    std::printf("    layered fronds march: mesh_cov=%zu holes=%zu (%.2f%%)\n", mesh_cov, holes, hole_frac * 100.0);
    JAGE_CHECK(mesh_cov > 1000 && hole_frac <= 0.03);
}

// Two rows of narrow slats seen between two frames: a ray that passes behind a slat of the near row finds the far row or nothing, never that slat again.
JAGE_TEST(impostorgpu, a_gap_behind_a_leaf_stays_open) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor gaps")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorPart rows;
    rows.mesh.name = "slat-rows";
    for (const float z : {0.7f, -0.7f}) for (int i = -4; i <= 4; ++i) {
        const float x = static_cast<float>(i) * 0.36f, y = 0.2f;
        const std::uint32_t base = static_cast<std::uint32_t>(rows.mesh.positions.size());
        const float corners[4][2] = {{-0.06f, 0}, {0.06f, 0}, {0.06f, 2}, {-0.06f, 2}};
        for (const auto& c : corners) { rows.mesh.positions.push_back({x + c[0], y + c[1], z}); rows.mesh.normals.push_back({0, 0, 1}); rows.mesh.uv0.push_back({0, 0}); }
        for (const std::uint32_t k : {0u, 1u, 2u, 0u, 2u, 3u}) rows.mesh.indices.push_back(base + k);
    }
    rows.surface.smoothness = 0.0f;
    rows.surface.double_sided = true;
    a::ImpostorSettings bake; bake.frames = 8; bake.frame_size = 128;
    std::string error;
    for (const float side : {1.4f, 2.8f, 4.2f}) {
        jage::ecs::World world;
        Single s;
        JAGE_CHECK(build_single(renderer, world, s, "slat-rows", rows, bake, {side, 2.1f, 7.6f}, {0.0f, 1.2f, 0.0f}, 1.0f, error));
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 160;
        rs.impostor_march_steps = 12;
        std::vector<std::uint8_t> images[2];
        std::size_t drawn[2] = {0, 0}, wrong = 0;
        for (int k = 0; k < 2; ++k) {
            rs.impostors = k == 1;
            JAGE_CHECK(renderer.render_to_image(world, rs, images[k], error) && renderer.stats().impostors == static_cast<std::uint32_t>(k));
        }
        for (std::size_t i = 0; i + 3 < images[0].size(); i += 4) {
            bool on[2];
            for (int k = 0; k < 2; ++k) { on[k] = images[k][i] + images[k][i + 1] + images[k][i + 2] > 12; drawn[k] += on[k]; }
            wrong += on[0] != on[1];
        }
        std::printf("    from %.1f m aside: the mesh draws %zu pixels, the impostor %zu, %zu differ\n", static_cast<double>(side), drawn[0], drawn[1], wrong);
        JAGE_CHECK(drawn[0] > 1500 && std::fabs(static_cast<double>(drawn[1]) / static_cast<double>(drawn[0]) - 1) < 0.08);
    }
}

// A solid's top seen at a grazing angle is hit on its surface, not inside the solid, where its own shadow blackens the pixel.
JAGE_TEST(impostorgpu, a_grazing_face_of_a_solid_is_hit_on_its_surface) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor grazing face")) return;
    rn::Renderer& renderer = *sh.renderer;
    a::ImpostorPart rock;
    rock.mesh = rn::make_cube(1.0f);
    rock.mesh.name = "grazing-rock";
    for (auto& v : rock.mesh.positions) v = {v.x * 2.8f, v.y * (v.x > 0 ? 1.5f : 0.9f), v.z * 1.7f};
    rock.surface.base_color[0] = 0.55f; rock.surface.base_color[1] = 0.50f; rock.surface.base_color[2] = 0.42f;
    rock.surface.smoothness = 0.1f;
    a::ImpostorSettings bake; bake.frames = 12; bake.frame_size = 128;
    std::string error;
    std::size_t solid = 0, dark = 0;
    for (const float height : {1.6f, 2.0f, 2.4f, 2.8f}) {
        for (const float side : {2.4f, 3.3f, 4.2f}) {
            jage::ecs::World world;
            Single s;
            JAGE_CHECK(build_single(renderer, world, s, "grazing-rock", rock, bake, {side, height, 7.0f}, {0, 0, 0}, 1.0f, error));
            rn::RenderSettings rs = rn::test_scene_settings();
            rs.width = rs.height = 160;
            rs.impostor_march_steps = 12;
            std::vector<std::uint8_t> mesh_img, imp_img;
            rs.impostors = false; JAGE_CHECK(renderer.render_to_image(world, rs, mesh_img, error));
            rs.impostors = true; JAGE_CHECK(renderer.render_to_image(world, rs, imp_img, error) && renderer.stats().impostors == 1);
            const auto luma = [&](const std::vector<std::uint8_t>& img, std::size_t x, std::size_t y) { const std::size_t i = (y * 160 + x) * 4; return img[i] + img[i + 1] + img[i + 2]; };
            for (std::size_t y = 2; y < 158; ++y) for (std::size_t x = 2; x < 158; ++x) {
                const int m = luma(mesh_img, x, y);
                int lo = m, hi = m;
                for (std::size_t dy = y - 2; dy <= y + 2; ++dy) for (std::size_t dx = x - 2; dx <= x + 2; ++dx) { lo = std::min(lo, luma(mesh_img, dx, dy)); hi = std::max(hi, luma(mesh_img, dx, dy)); }
                if (lo < 120 || hi - lo > 40) continue;  // a face's inside: no edge within two pixels
                ++solid;
                if (luma(imp_img, x, y) * 2 >= m) continue;
                ++dark;
                std::printf("    dark at %zu, %zu from %.1f, %.1f: %d for the mesh's %d\n", x, y, static_cast<double>(side), static_cast<double>(height), luma(imp_img, x, y), m);
            }
        }
    }
    std::printf("    grazing faces: %zu pixels, %zu dark\n", solid, dark);
    JAGE_CHECK(solid > 10000 && dark <= 1);  // one of 65,845 is dark still, a known fault
}

// A graph tree sways via _TreeWind and _TreeWindMatrices in both live and written captures.
JAGE_TEST(impostorgpu, a_graph_tree_sways_with_tree_wind_globals_and_live_capture) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor graph tree wind")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    const jage::test::TempDir dir_tmp("impostor-tree-wind", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorTreeWind", error));
    JAGE_CHECK(p::create_directories(p::join(dir, "assets/models")) && p::create_directories(p::join(dir, "assets/graphs")) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(dir, std::string("assets/models/") + f), bytes));
    }

    sg::Graph g = sg::new_graph("tree-wind", sg::TargetMaterial::Lit);
    {
        auto add_prop = [&](const char* id, const char* name, const char* ref, sg::PropertyType ty, std::array<float, 4> val, bool global = false, std::uint32_t arr = 0) {
            sg::Property pr; pr.id = id; pr.name = name; pr.reference = ref; pr.type = ty; for (std::size_t vi = 0; vi < 4; ++vi) pr.value[vi] = val[vi];
            pr.declaration = global ? sg::Declaration::Global : sg::Declaration::PerMaterial;
            pr.array_length = arr;
            g.properties.push_back(pr);
        };
        add_prop("p0", "Col", "_Col", sg::PropertyType::Color, {0.18f, 0.55f, 0.14f, 1.0f});
        add_prop("p1", "WindForest", "_WindForest", sg::PropertyType::Float, {0.0f, 0, 0, 0});
        add_prop("p2", "WindMatrices", "_WindMatrices", sg::PropertyType::Float, {6.0f, 0, 0, 0});
        add_prop("p3", "CrownCentre", "_CrownCentre", sg::PropertyType::Vector4, {0.0f, 5.0f, 0.0f, 0.5f});
        add_prop("p4", "TreeWind", "_TreeWind", sg::PropertyType::Vector4, {0, 0, 0, 0}, true);
        add_prop("p5", "TreeWindMatrices", "_TreeWindMatrices", sg::PropertyType::Vector4, {0, 0, 0, 0}, true, 18);
        std::string pn, pos, cf;
        json::Object op, opos;
        op.emplace_back("property", json::Value("p0"));
        opos.emplace_back("space", json::Value("object"));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(std::move(op)), pn, error) &&
                   sg::add_node(g, "Position", 0, 0, json::Value(std::move(opos)), pos, error));
        json::Object cfs;
        cfs.emplace_back("function", json::Value("TreeWindVtx"));
        cfs.emplace_back("source_type", json::Value("string"));
        cfs.emplace_back("body", json::Value(
            "OutPosOS = PosOS;\n"
            "if (_TreeWind.x > 0.5 && _WindMatrices > 0.5) {\n"
            "  float3 treeAbs = sg_object_position() + sg_render_origin;\n"
            "  float windOffset = frac(0.6180340 * treeAbs.x + 0.4142136 * treeAbs.z);\n"
            "  float3 q = sg_transform_object_to_world_dir(PosOS, false);\n"
            "  int f = (int)(_WindForest + 0.5);\n"
            "  int n = (int)(_WindMatrices + 0.5);\n"
            "  int i0 = (int)fmod(floor(windOffset * float(n)), float(n));\n"
            "  int m0 = (f * 6 + i0) * 3;\n"
            "  float3x3 wm = float3x3(_TreeWindMatrices[m0].xyz, _TreeWindMatrices[m0 + 1].xyz, _TreeWindMatrices[m0 + 2].xyz);\n"
            "  q = lerp(q, mul(wm, q), 0.10);\n"
            "  float s = _TreeWind.z; float t = _TreeWind.w; float h = max(q.y, 0.0);\n"
            "  q.x += radians(1.0 + 8.0 * s) * (0.65 + 0.35 * sin(6.2831853 * 0.3 * t + 6.2831853 * windOffset)) * h * saturate(h / 8.0);\n"
            "  OutPosOS = sg_transform_world_to_object_dir(q, false);\n"
            "}\n"));
        auto port = [](std::int64_t id, const char* name) { json::Object pt; pt.emplace_back("id", json::Value(id)); pt.emplace_back("name", json::Value(name)); pt.emplace_back("type", json::Value("vector3")); return json::Value(std::move(pt)); };
        json::Array ins, outs; ins.push_back(port(0, "PosOS")); outs.push_back(port(1, "OutPosOS"));
        cfs.emplace_back("inputs", json::Value(std::move(ins))); cfs.emplace_back("outputs", json::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(cfs)), cf, error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        std::string b_pos; for (const std::string& b : g.vertex_blocks) if (g.find_node(b)->setting("descriptor") == "VertexDescription.Position") b_pos = b;
        if (b_pos.empty()) JAGE_CHECK(sg::add_block(g, "VertexDescription.Position", b_pos, error));
        JAGE_CHECK(sg::connect(g, pn, 0, b_base, 0, error) && sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, cf, 1, b_pos, 0, error));
    }
    JAGE_CHECK(p::write_text(p::join(dir, "assets/graphs/tree_wind.shadergraph.json"), g.write() + "\n"));
    const json::Value mat_val = sg::default_material(g, "graphs/tree_wind.shadergraph.json", "tree_wind");
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/tree_wind.material.json"), json::write(mat_val) + "\n"));

    std::string mesh_id, mat_id;
    a::Database db(dir);
    JAGE_CHECK(db.open());
    db.scan();
    for (const a::AssetRecord& r : db.records()) {
        for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh_id = sub.id.str();
        if (r.path == "materials/tree_wind.material.json") mat_id = r.id.str();
    }
    JAGE_CHECK(db.save() && !mesh_id.empty() && !mat_id.empty());
    if (mesh_id.empty() || mat_id.empty()) return;

    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    jage::scene::Entity& e = doc.create("WindTree", {});
    json::Value tr, mr, imp;
    json::ParseError perr;
    JAGE_CHECK(json::parse(R"({ "position": [0, 0, 0] })", tr, perr));
    JAGE_CHECK(json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\" }", mr, perr));
    JAGE_CHECK(json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 1.0, "frames": 8, "frame_size": 64 })", imp, perr));
    e.components["Transform"] = tr; e.components["MeshRenderer"] = mr; e.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());

    jage::jobs::ScopedStart pool;
    std::vector<rn::ProjectImpostor> live_out, written_out;
    // Bug: play drew the mesh for a missing capture and named neither the mesh nor the material
    std::string bind_error, missing_error;
    std::vector<rn::ProjectImpostor> none, packed;
    std::vector<rn::ImpostorFailure> failures;
    JAGE_CHECK(!rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", none, missing_error, rn::ImpostorDerivation{.capture = false, .failures = &failures}) && none.empty());
    std::printf("    without a capture: %s\n", missing_error.c_str());
    JAGE_CHECK(missing_error.find("Cube") != std::string::npos && missing_error.find("tree_wind.material.json") != std::string::npos && missing_error.find("is missing") != std::string::npos);
    JAGE_CHECK(failures.size() == 1 && failures[0].entity == "WindTree" && failures[0].mesh == mesh_id && failures[0].material == mat_id && failures[0].entities == 1 && failures[0].reason.find("is missing") != std::string::npos);
    // a machine without a graphics device binds the scene without it and says what is missing
    std::string had;
    const bool was_set = p::get_env("JAGE_RHI_NO_NATIVE_DEVICE", had);
    JAGE_CHECK(p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", "1"));
    JAGE_CHECK(!rn::bind_project_assets(renderer, project, db, doc, bind_error) && bind_error.find("Cube") != std::string::npos && bind_error.find("graphics device") != std::string::npos &&
               bind_error.find("jage impostor capture --write") != std::string::npos && !failures.empty() && !renderer.impostor_bound(failures[0].key));
    JAGE_CHECK(was_set ? p::set_env("JAGE_RHI_NO_NATIVE_DEVICE", had) : p::unset_env("JAGE_RHI_NO_NATIVE_DEVICE"));
    const bool ok_l = rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, "desktop", live_out, error, rn::ImpostorDerivation{.need_raw_atlases = true, .renderer = &renderer});
    if (!ok_l) std::printf("    live derive err: %s\n", error.c_str());
    JAGE_CHECK(ok_l && live_out.size() == 1 && live_out[0].captured);
    for (const bool made : {true, false}) {
        JAGE_CHECK(rn::derive_project_impostors(project, db, doc, rn::RenderSettings{}, jage::shaders::default_profile(), packed, bind_error, rn::ImpostorDerivation{.renderer = &renderer}));
        JAGE_CHECK(!packed.empty() && !packed.back().captured);  // the capture of the call before is in the cache
        JAGE_CHECK(!packed.empty() && packed.back().baked == made && packed.back().packed_hit != made);
    }
    const bool ok_w = rn::capture_project_impostors(&renderer, project, db, doc, rn::RenderSettings{}, "", true, written_out, error);
    if (!ok_w) std::printf("    written capture err: %s\n", error.c_str());
    JAGE_CHECK(ok_w && written_out.size() == 1);
    if (live_out.size() != 1 || written_out.size() != 1) return;
    const bool bound = rn::bind_project_assets(renderer, project, db, doc, bind_error);
    if (!bound) std::printf("    bind err: %s\n", bind_error.c_str());
    JAGE_CHECK(bound && renderer.impostor_bound(live_out[0].key));

    a::ImpostorPart tall = rn::make_impostor_tree();
    for (a::Vec3& v : tall.mesh.positions) { v.x *= 2.5f; v.y *= 3.0f; v.z *= 2.5f; }
    std::vector<std::string> mi;
    const std::uint32_t m_graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "imp-st-wind-mat", g, "tree_wind", mat_val, {}, sg::GenerateOptions{}, mi);
    JAGE_CHECK(m_graph != 0xFFFFFFFFu);
    rn::ImpostorCapturePart cp; cp.mesh = tall.mesh; cp.material = m_graph; cp.double_sided = true;
    a::ImpostorSettings bake; bake.frames = 12; bake.frame_size = 128;
    a::ImpostorBlob blob;
    std::vector<std::string> ci;
    JAGE_CHECK(renderer.capture_impostor(std::span<const rn::ImpostorCapturePart>(&cp, 1), bake, blob, error, &ci));
    JAGE_CHECK(live_out[0].blob.tree_wind[1] > 5.5f && written_out[0].blob.tree_wind[1] > 5.5f);
    for (int k = 0; k < 8; ++k) JAGE_CHECK(std::fabs(live_out[0].blob.tree_wind[k] - written_out[0].blob.tree_wind[k]) < 1e-4f);
    for (int k = 0; k < 3; ++k) blob.wind[k] = live_out[0].blob.wind[k];
    for (int k = 0; k < 8; ++k) blob.tree_wind[k] = live_out[0].blob.tree_wind[k];
    a::ImpostorTextures enc;
    JAGE_CHECK(a::encode_impostor_textures(blob, "desktop", enc, error));
    const std::uint32_t m_imp = renderer.add_impostor("imp-st-wind", blob, enc, renderer.materials().record(m_graph));
    const std::uint32_t mesh_h = renderer.meshes().add_primitive("imp-st-wind-mesh", tall.mesh);
    JAGE_CHECK(m_imp != 0xFFFFFFFFu && mesh_h != 0);

    constexpr std::uint64_t kMeshId = 0x771301, kMatId = 0x771302;
    rn::Impostor ic; ic.screen_fraction = 1.0f; ic.frames = 12; ic.frame_size = 128;
    renderer.bind_mesh(kMeshId, mesh_h); renderer.bind_material(kMatId, m_graph);
    renderer.bind_impostor(rn::impostor_key(kMeshId, kMatId, ic), m_imp);

    jage::ecs::World world;
    const jage::ecs::TypeId obj_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
    const jage::ecs::Entity obj = world.create(obj_t);
    world.get<rn::MeshRenderer>(obj)->mesh.id = kMeshId; world.get<rn::MeshRenderer>(obj)->material.id = kMatId;
    *world.get<rn::Impostor>(obj) = ic;
    const jage::ecs::TypeId sun_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity sun = world.create(sun_t);
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-35, 30, 0);
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional; rn::set_reference_intensity(*world.get<rn::Light>(sun), 2.5f);
    const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(cam_t);
    const jage::schema::Vec3 eye{0.0f, 3.5f, 18.0f};
    world.get<jage::scene::Transform>(cam)->position = eye;
    world.get<jage::scene::Transform>(cam)->rotation = look_rotation(eye, {0.0f, 3.5f, 0.0f});
    world.get<rn::Camera>(cam)->fov = 40; world.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
    world.get<rn::Camera>(cam)->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    world.advance_tick();

    std::vector<float> mats(18 * 4, 0.0f);
    const float ang = 0.25f, ca = std::cos(ang), sa = std::sin(ang);
    for (int m = 0; m < 6; ++m) {
        const std::size_t r0 = static_cast<std::size_t>(m * 3) * 4;
        mats[r0 + 0] = ca; mats[r0 + 1] = sa; mats[r0 + 2] = 0.0f;
        mats[r0 + 4] = -sa; mats[r0 + 5] = ca; mats[r0 + 6] = 0.0f;
        mats[r0 + 8] = 0.0f; mats[r0 + 9] = 0.0f; mats[r0 + 10] = 1.0f;
    }
    renderer.set_global_vectors("_TreeWindMatrices", mats);

    auto centroid_x = [](const std::vector<std::uint8_t>& im, std::size_t& count) {
        double sx = 0.0; count = 0;
        for (std::size_t y = 0; y < 128; ++y) for (std::size_t x = 0; x < 128; ++x) {
            const std::size_t o = (y * 128 + x) * 4;
            if (im[o + 1] > im[o] + 10) { sx += static_cast<double>(x); ++count; }
        }
        return count ? sx / static_cast<double>(count) : 0.0;
    };

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 128; rs.impostor_march_steps = 12; rs.impostor_wind = true;
    const float rest_w[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    const float gust_w[4] = {1.0f, 1.0f, 0.85f, 0.833f};
    std::vector<std::uint8_t> imp_rest, imp_gust, mesh_rest, mesh_gust;
    renderer.set_global_vector("_TreeWind", rest_w);
    rs.impostors = true; JAGE_CHECK(renderer.render_to_image(world, rs, imp_rest, error));
    rs.impostors = false; JAGE_CHECK(renderer.render_to_image(world, rs, mesh_rest, error));
    renderer.set_global_vector("_TreeWind", gust_w);
    rs.impostors = true; JAGE_CHECK(renderer.render_to_image(world, rs, imp_gust, error));
    rs.impostors = false; JAGE_CHECK(renderer.render_to_image(world, rs, mesh_gust, error));
    renderer.set_global_vector("_TreeWind", rest_w);

    std::size_t cr = 0, cg = 0, mr_c = 0, mg_c = 0;
    const double ix_r = centroid_x(imp_rest, cr), ix_g = centroid_x(imp_gust, cg);
    const double mx_r = centroid_x(mesh_rest, mr_c), mx_g = centroid_x(mesh_gust, mg_c);
    const double imp_shift = ix_g - ix_r, mesh_shift = mx_g - mx_r;
    std::printf("    graph tree wind: imp_shift=%+.2fpx mesh_shift=%+.2fpx cov=%zu/%zu\n", imp_shift, mesh_shift, cg, cr);
    JAGE_CHECK(cr > 300 && cg > 300 && imp_shift > 2.5 && mesh_shift > 2.5);
    JAGE_CHECK(std::fabs(imp_shift - mesh_shift) <= std::max(3.0, 0.40 * std::fabs(mesh_shift)));
}

// An opaque graph with a Scene Depth node draws byte-identically with and without the depth-normals prepass.
JAGE_TEST(impostorgpu, opaque_graph_scene_depth_is_unaffected_by_prepass) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor prepass scope")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    std::string error;
    sg::Graph g = sg::new_graph("opaque-scene-depth", sg::TargetMaterial::Unlit);
    {
        json::Object s; s.emplace_back("mode", json::Value("linear01"));
        std::string sd;
        JAGE_CHECK(sg::add_node(g, "SceneDepth", 0, 0, json::Value(std::move(s)), sd, error));
        const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
        JAGE_CHECK(sg::connect(g, sd, 1, b_base, 0, error));
    }
    const json::Value mat_val = sg::default_material(g, "opaque_sd", "opaque_sd");
    std::vector<std::string> mi;
    const std::uint32_t m_sd = rn::add_graph_material(renderer.materials(), renderer.textures(), "imp-opaque-sd-mat", g, "opaque_sd", mat_val, {}, sg::GenerateOptions{}, mi);
    const std::uint32_t box_h = renderer.meshes().add_primitive("imp-opaque-sd-box", rn::make_cube(3.0f));
    JAGE_CHECK(m_sd != 0xFFFFFFFFu && box_h != 0);

    constexpr std::uint64_t kBoxMesh = 0x771401, kBoxMat = 0x771402;
    renderer.bind_mesh(kBoxMesh, box_h); renderer.bind_material(kBoxMat, m_sd);
    jage::ecs::World world;
    const jage::ecs::TypeId bt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity box = world.create(bt);
    world.get<rn::MeshRenderer>(box)->mesh.id = kBoxMesh; world.get<rn::MeshRenderer>(box)->material.id = kBoxMat;
    const jage::ecs::TypeId ct[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity cam = world.create(ct);
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 6.0f};
    world.get<rn::Camera>(cam)->fov = 45; world.get<rn::Camera>(cam)->far_plane = 100.0f;
    world.advance_tick();

    rn::RenderSettings rs = rn::test_scene_settings();
    rs.width = rs.height = 64; rs.msaa = 1;
    std::vector<std::uint8_t> with_pre, without_pre;
    rs.depth_normals_prepass = true; JAGE_CHECK(renderer.render_to_image(world, rs, with_pre, error));
    rs.depth_normals_prepass = false; JAGE_CHECK(renderer.render_to_image(world, rs, without_pre, error));
    std::size_t diff = 0;
    for (std::size_t i = 0; i < with_pre.size() && i < without_pre.size(); ++i) if (with_pre[i] != without_pre[i]) ++diff;
    std::printf("    opaque SceneDepth with vs without prepass: diff_bytes=%zu\n", diff);
    JAGE_CHECK(with_pre.size() == without_pre.size() && diff == 0);
}

namespace {
// A project whose scene "main" holds one cube with an Impostor, drawn with a shader graph's material (or a Lit one).
struct PropProject {
    jage::test::TempDir tmp;
    jage::scene::Project project;
    jage::scene::Document doc;
    std::uint64_t mesh = 0, material = 0, key = 0;
    rn::Impostor impostor;
    bool ok = false;

    PropProject(const char* name, bool graph) : tmp(name, false) {
        namespace sg = jage::shadergraph;
        namespace json = jage::core::json;
        const std::string& dir = tmp.path();
        std::string error;
        if (!jage::scene::Project::create(dir, name, error)) return;
        for (const char* d : {"assets/models", "assets/graphs", "assets/materials"}) if (!p::create_directories(p::join(dir, d))) return;
        for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
            std::vector<std::uint8_t> bytes;
            if (!p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) || !p::write_file(p::join(dir, std::string("assets/models/") + f), bytes)) return;
        }
        if (graph) {
            sg::Graph g = sg::new_graph("prop", sg::TargetMaterial::Lit);
            sg::Property tint;
            tint.id = "p0"; tint.name = "Tint"; tint.reference = "_Tint"; tint.type = sg::PropertyType::Color;
            tint.value = {0.1f, 0.8f, 0.1f, 1.0f};
            g.properties.push_back(tint);
            std::string node;
            json::Object o;
            o.emplace_back("property", json::Value("p0"));
            if (!sg::add_node(g, "Property", 0, 0, json::Value(std::move(o)), node, error)) return;
            if (!sg::connect(g, node, 0, find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error), 0, error)) return;
            if (!p::write_text(p::join(dir, "assets/graphs/prop.shadergraph.json"), g.write() + "\n")) return;
        }
        if (!paint(graph, "0.1, 0.8, 0.1")) return;
        a::Database db(dir);
        if (!db.open()) return;
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh = sub.id.value;
            if (r.path == "materials/prop.material.json") material = r.id.value;
        }
        if (!db.save() || !db.save_manifest() || mesh == 0 || material == 0 || !project.open(dir, error)) return;
        impostor.frames = 4;
        impostor.frame_size = 32;
        impostor.screen_fraction = 1.0f;
        key = rn::impostor_key(mesh, material, impostor);
        std::vector<jage::scene::Issue> issues;
        if (!doc.load(scene_dir(project, "main"), issues)) return;
        ok = add("Prop", 4, 32);
    }
    // One more cube with an impostor of its own grid.
    [[nodiscard]] bool add(const char* name, std::uint32_t frames, std::uint32_t frame_size) {
        namespace json = jage::core::json;
        jage::scene::Entity& e = doc.create(name, {});
        json::ParseError perr;
        return json::parse("{ \"mesh\": \"" + a::AssetId{mesh}.str() + "\", \"material\": \"" + a::AssetId{material}.str() + "\" }", e.components["MeshRenderer"], perr) &&
               json::parse("{ \"screen_fraction\": 1.0, \"frames\": " + std::to_string(frames) + ", \"frame_size\": " + std::to_string(frame_size) + " }", e.components["Impostor"], perr);
    }
    [[nodiscard]] bool paint(bool graph, const char* rgb) const {
        const std::string text = graph ? std::string(R"({"format": "jage-material", "version": 2, "name": "prop", "shader": "ShaderGraph", "graph": "graphs/prop.shadergraph.json", "properties": {"_Tint": [)") + rgb + ", 1.0]}}\n"
                                       : std::string(R"({"format": "jage-material", "version": 2, "name": "prop", "shader": "Lit", "properties": {"_BaseColor": [)") + rgb + ", 1.0]}}\n";
        return p::write_text(p::join(tmp.path(), "assets/materials/prop.material.json"), text);
    }
    // The prop at the origin, far enough for its impostor, a sun and a camera.
    void place(jage::ecs::World& world) const {
        const jage::ecs::TypeId obj_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
        const jage::ecs::Entity obj = world.create(obj_t);
        world.get<rn::MeshRenderer>(obj)->mesh.id = mesh;
        world.get<rn::MeshRenderer>(obj)->material.id = material;
        *world.get<rn::Impostor>(obj) = impostor;
        const jage::ecs::TypeId sun_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity sun = world.create(sun_t);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-35, 30, 0);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*world.get<rn::Light>(sun), 2.5f);
        const jage::ecs::TypeId cam_t[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_t);
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 8.0f};
        world.get<rn::Camera>(cam)->fov = 40;
        world.get<rn::Camera>(cam)->clear_flags = rn::CameraClearFlags::SolidColor;
        world.get<rn::Camera>(cam)->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        world.advance_tick();
    }
};

std::shared_ptr<a::Database> opened(const std::string& dir) {
    auto db = std::make_shared<a::Database>(dir);
    if (!db->open()) return nullptr;
    db->scan();
    return db;
}
// Upload steps without a budget, or none for a view that does not draw, until `done` or a minute is over.
bool step_until(rn::ImpostorsBeside& beside, const std::function<bool(const rn::ImpostorWork&)>& done, bool draws = true, std::uint64_t* uploaded = nullptr) {
    auto last = beside.work();
    jage::test::HangDeadline stall;
    while (stall.open()) {
        std::uint64_t spent = 0;
        if (draws) beside.upload(std::numeric_limits<std::int64_t>::max(), spent);
        if (uploaded != nullptr) *uploaded += spent;
        const auto now = beside.work();
        if (done(now)) return true;
        if (now.steps != last.steps || now.bound != last.bound) stall = jage::test::HangDeadline{};
        last = now;
        p::sleep_ns(1'000'000);
    }
    std::printf("    stalled after %llu steps and %llu binds, %u loading, %u left, %u refused\n",
                static_cast<unsigned long long>(last.steps), static_cast<unsigned long long>(last.bound), last.loading, last.left, last.refused);
    return false;
}
}  // namespace

namespace {
// Counts the questions for its free memory, and those that run or begin once the one who asks was closed. A held one lasts until then, 0.3 s at most.
class AskedDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    explicit AskedDevice(std::unique_ptr<jage::rhi::Device> inner) : ForwardingDevice(std::move(inner), "asked") {}
    std::optional<std::uint64_t> free_upload_memory() const noexcept override {
        asked.fetch_add(1);
        for (int ms = 0; ms < 300 && held.load() && !closed.load(); ++ms) p::sleep_ns(1'000'000);
        if (closed.load()) late.fetch_add(1);
        return ForwardingDevice::free_upload_memory();
    }
    mutable std::atomic<std::uint32_t> asked{0}, late{0};
    std::atomic<bool> held{false}, closed{false};
};
}  // namespace

// Bug: the threads asked a renderer that was gone how much memory is free. A question on its way ends before the close does, and a thread
// that the close wakes asks none; the renderer stays here, so a question too many is counted instead of read from freed memory.
JAGE_TEST(impostor, a_closed_maker_asks_the_device_nothing_more) {
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    dd.prefer_native = false;
    for (const bool held : {true, false}) {
        AskedDevice device(jage::rhi::create_device(dd));
        rn::Renderer renderer(device);
        const jage::scene::Project none;
        const auto beside = std::make_shared<rn::ImpostorsBeside>(renderer, none);
        device.held.store(held);
        std::vector<rn::ImpostorRequest> one(1);  // of a mesh nobody binds: the thread asks, finds nothing to do and waits
        one[0].key = 1;
        beside->want(std::move(one), rn::Renderer::AssetOwner::Caller);
        const jage::test::HangDeadline most;
        while (device.asked.load() == 0 && most.open()) p::sleep_ns(1'000'000);
        if (!held) p::sleep_ns(200'000'000);
        device.held.store(true);  // one the close wakes is still there after it
        beside->close();
        device.closed.store(true);
        while (!beside->closed() && most.open()) p::sleep_ns(1'000'000);
        std::printf("    closed %s: %u questions, %u of them past the close\n", held ? "during a question" : "while the thread waits", device.asked.load(), device.late.load());
        JAGE_CHECK(device.asked.load() != 0 && beside->closed());
        JAGE_CHECK(device.late.load() == 0);
    }
    rn::ImpostorsBeside::finish_closed();
}

// A scene's bind returns before a missing capture or bake: the mesh draws, then the impostor, and a changed material makes it anew.
JAGE_TEST(impostorgpu, a_mesh_draws_until_the_impostor_made_beside_the_frames_is_there) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    for (const bool graph : {true, false}) {
        PropProject prop(graph ? "impostor-beside-graph" : "impostor-beside-lit", graph);
        JAGE_CHECK(prop.ok);
        if (!prop.ok) return;
        std::string error;
        rn::Renderer renderer(*sh.device);
        JAGE_CHECK(renderer.init(error));
        renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
        rn::ImpostorsBeside& beside = *renderer.impostors_beside();
        std::shared_ptr<a::Database> db = opened(prop.tmp.path());
        JAGE_CHECK(db != nullptr);
        if (db == nullptr) return;
        beside.source(db);
        rn::ImpostorsBeside::hold(true);
        JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error) && error.empty() && !renderer.impostor_bound(prop.key));
        // the cache was asked, the capture waits at its first step, and nothing counts as loading any more
        JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.left == 1 && w.loading == 0; }) && !renderer.impostor_bound(prop.key));
        jage::ecs::World world;
        prop.place(world);
        rn::RenderSettings rs = rn::test_scene_settings();
        rs.width = rs.height = 128;
        std::vector<std::uint8_t> as_mesh, as_impostor, repainted;
        // pixels whose red (0) or green (1) stands twice above the other of the two
        const auto painted = [](const std::vector<std::uint8_t>& im, std::size_t channel) {
            std::size_t n = 0;
            for (std::size_t i = 0; i + 3 < im.size(); i += 4) n += im[i + channel] > 8 && im[i + channel] > 2 * im[i + 1 - channel] ? 1 : 0;
            return n;
        };
        JAGE_CHECK(renderer.render_to_image(world, rs, as_mesh, error) && renderer.stats().impostors == 0);
        const auto covered = [](const std::vector<std::uint8_t>& im) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < im.size(); i += 4) n += im[i] + im[i + 1] + im[i + 2] > 30 ? 1 : 0; return n; };
        JAGE_CHECK(covered(as_mesh) > 200);
        rn::ImpostorsBeside::hold(false);
        std::uint64_t uploaded = 0;  // by the frame's step: none where the loader threads make the atlases
        JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 1; }, true, &uploaded) && renderer.impostor_bound(prop.key));
        JAGE_CHECK((uploaded == 0) == (sh.device->capabilities().binding != jage::rhi::BindingModel::TextureSlots));
        JAGE_CHECK(renderer.render_to_image(world, rs, as_impostor, error) && renderer.stats().impostors == 1);
        const rn::ImpostorWork first = beside.work();
        std::printf("    %s: mesh covers %zu pixels, impostor %zu, captured %llu, made %llu\n", graph ? "graph" : "lit", covered(as_mesh), covered(as_impostor), static_cast<unsigned long long>(first.captured),
                    static_cast<unsigned long long>(first.baked));
        JAGE_CHECK(first.captured == (graph ? 1u : 0u) && first.baked == 1 && first.left == 0 && first.refused == 0 && covered(as_impostor) > 200);
        const std::size_t textures = renderer.textures().count();
        // red instead of green: made anew by itself and swapped, the former atlases gone
        JAGE_CHECK(prop.paint(graph, "0.8, 0.1, 0.1"));
        db = opened(prop.tmp.path());
        beside.source(db);
        JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 2; }) && renderer.impostor_bound(prop.key) && renderer.textures().count() == textures);
        JAGE_CHECK(renderer.render_to_image(world, rs, repainted, error) && renderer.stats().impostors == 1);
        std::printf("    repainted: green %zu to %zu pixels, red %zu to %zu\n", painted(as_impostor, 1), painted(repainted, 1), painted(as_impostor, 0), painted(repainted, 0));
        JAGE_CHECK(painted(as_impostor, 1) > 100 && painted(as_impostor, 0) == 0 && painted(repainted, 0) > 100 && painted(repainted, 1) == 0);
        // a second start finds it in the cache: loading until it is bound, nothing made
        rn::Renderer again(*sh.device);
        JAGE_CHECK(again.init(error));
        again.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(again, prop.project));
        again.impostors_beside()->source(db);
        JAGE_CHECK(rn::bind_project_assets(again, prop.project, *db, prop.doc, error, nullptr, rn::Renderer::AssetOwner::Scenes) && again.impostors_beside()->work().loading == 1);
        JAGE_CHECK(step_until(*again.impostors_beside(), [](const rn::ImpostorWork& w) { return w.bound == 1; }) && again.impostors_beside()->work().baked == 0 && again.impostors_beside()->work().loading == 0);
        // its mesh is released with nobody drawing it, and the impostor with it; the scene comes back and has both, nothing made
        again.release_unused_assets(jage::scene::AssetUsers(again.scene_asset_ids()));
        jage::ecs::World empty;
        JAGE_CHECK(again.render_to_image(empty, rs, as_mesh, error) && !again.impostor_bound(prop.key) && again.bound_mesh(prop.mesh) == 0);
        JAGE_CHECK(step_until(*again.impostors_beside(), [](const rn::ImpostorWork& w) { return w.left == 0; }));
        JAGE_CHECK(rn::bind_project_assets(again, prop.project, *db, prop.doc, error, nullptr, rn::Renderer::AssetOwner::Scenes) && step_until(*again.impostors_beside(), [](const rn::ImpostorWork& w) { return w.bound == 2; }));
        JAGE_CHECK(again.render_to_image(world, rs, as_impostor, error) && again.stats().impostors == 1 && again.impostors_beside()->work().baked == 0);
    }
}

// The renderer goes while a capture runs: its threads end after the view they are in, and nothing half made is kept.
JAGE_TEST(impostorgpu, a_renderer_that_goes_stops_the_capture_beside_it) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-stop", true);
    JAGE_CHECK(prop.ok);
    if (!prop.ok) return;
    std::string error;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    rn::ImpostorsBeside::hold(true);
    {
        rn::Renderer renderer(*sh.device);
        JAGE_CHECK(renderer.init(error));
        renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
        renderer.impostors_beside()->source(db);
        JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error));
        JAGE_CHECK(step_until(*renderer.impostors_beside(), [](const rn::ImpostorWork& w) { return w.left == 1; }));
    }
    rn::ImpostorsBeside::hold(false);
    std::vector<rn::ProjectImpostor> out;
    JAGE_CHECK(!rn::derive_project_impostors(prop.project, *db, prop.doc, rn::RenderSettings{}, jage::shaders::default_profile(), out, error, rn::ImpostorDerivation{.capture = false}) && out.empty());
}

namespace {
// A graphics device whose work fails after some more submits, in each of the three ways a device has to say so.
class FailingDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    enum class Way : std::uint8_t { None, Lost, Failed, Refused };
    explicit FailingDevice(jage::rhi::Device* inner) : ForwardingDevice(std::unique_ptr<jage::rhi::Device>(inner), "failing"), native_(inner->capabilities()) {}
    void fail(Way way, int submits) { way_ = way; left_ = submits; }
    const jage::rhi::Capabilities& capabilities() const noexcept override { return native_; }
    std::uint64_t submit(jage::rhi::QueueType q, std::span<jage::rhi::CommandList* const> l) override { left_ = std::max(left_ - 1, 0); return ForwardingDevice::submit(q, l); }
    std::string lost_reason() const override { return failed(Way::Lost) ? "removed by the test" : ForwardingDevice::lost_reason(); }
    std::uint64_t gpu_errors() const noexcept override { return ForwardingDevice::gpu_errors() + (failed(Way::Failed) ? 1 : 0); }
    std::uint64_t refused_submits() const noexcept override { return ForwardingDevice::refused_submits() + (failed(Way::Refused) ? 1 : 0); }

private:
    [[nodiscard]] bool failed(Way way) const noexcept { return way_ == way && left_ == 0; }
    jage::rhi::Capabilities native_;
    Way way_ = Way::None;
    int left_ = 0;
};
std::unique_ptr<jage::rhi::Device> capture_device() {
    jage::rhi::DeviceDesc dd;
    dd.validation = false;
    return jage::rhi::create_device(dd);
}
}  // namespace

// A device that fails during a capture leaves nothing behind: no impostor, no cached capture and no file.
JAGE_TEST(impostorgpu, a_capture_a_failed_device_drew_is_kept_nowhere) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "an impostor capture on a failing device")) return;
    PropProject prop("impostor-failed-device", true);
    JAGE_CHECK(prop.ok);
    if (!prop.ok) return;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    FailingDevice device(capture_device().release());
    rn::Renderer renderer(device);
    bool wrote = false;
    std::vector<rn::ImpostorFailure> failures;
    rn::ImpostorDerivation how;
    how.renderer = &renderer;
    how.write_captures = true;
    how.wrote_capture = &wrote;
    how.failures = &failures;
    std::vector<rn::ProjectImpostor> out;
    for (const FailingDevice::Way way : {FailingDevice::Way::Lost, FailingDevice::Way::Failed, FailingDevice::Way::Refused}) {
        std::string error, missing;
        failures.clear();
        device.fail(way, 5);
        JAGE_CHECK(!rn::derive_project_impostors(prop.project, *db, prop.doc, rn::RenderSettings{}, jage::shaders::default_profile(), out, error, how) && out.empty() && !wrote);
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(failures.size() == 1 && failures[0].cause == rn::ImpostorFailure::Cause::Device && error.find("graphics device") != std::string::npos);
        JAGE_CHECK(!rn::derive_project_impostors(prop.project, *db, prop.doc, rn::RenderSettings{}, jage::shaders::default_profile(), out, missing, rn::ImpostorDerivation{.capture = false}) && out.empty());
    }
    std::string error;
    device.fail(FailingDevice::Way::None, 0);
    JAGE_CHECK(rn::derive_project_impostors(prop.project, *db, prop.doc, rn::RenderSettings{}, jage::shaders::default_profile(), out, error, how) && out.size() == 1 && out[0].captured && wrote);
    JAGE_CHECK(!out.empty() && p::exists(p::join(prop.tmp.path(), out[0].capture_path)));
}

// The memory a capture took on its device is free before the next one.
JAGE_TEST(impostorgpu, captures_one_after_the_other_take_the_memory_of_one) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "the memory of impostor captures")) return;
    PropProject prop("impostor-capture-memory", true);
    JAGE_CHECK(prop.ok && prop.add("Large", 4, 256));
    if (!prop.ok) return;
    rn::ImpostorCaptureDevice device;
    std::vector<std::uint64_t> bytes;
    for (const char* tint : {"0.1, 0.8, 0.1", "0.8, 0.1, 0.1", "0.1, 0.1, 0.8"}) {
        JAGE_CHECK(prop.paint(true, tint));
        const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
        rn::ImpostorDerivation how;
        how.device = &device;
        std::vector<rn::ProjectImpostor> out;
        std::string error;
        JAGE_CHECK(db != nullptr && rn::derive_project_impostors(prop.project, *db, prop.doc, rn::RenderSettings{}, jage::shaders::default_profile(), out, error, how) && out.size() == 2 && out[1].captured);
        if (device.device() == nullptr) return;
        bytes.push_back(device.device()->allocated_bytes());
    }
    std::printf("    after three captures: %.2f, %.2f, %.2f MiB\n", static_cast<double>(bytes[0]) / 1048576.0, static_cast<double>(bytes[1]) / 1048576.0, static_cast<double>(bytes[2]) / 1048576.0);
    JAGE_CHECK(bytes[0] > 0 && bytes[2] <= bytes[1] + (std::uint64_t{1} << 20));
}

// Parts without an area draw nothing: refused, never kept as an impostor nobody sees.
JAGE_TEST(impostorgpu, a_capture_that_covers_no_texel_is_refused) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "an impostor capture of nothing")) return;
    namespace sg = jage::shadergraph;
    const sg::Graph g = sg::new_graph("capture-nothing", sg::TargetMaterial::Lit);
    std::vector<std::string> issues;
    rn::ImpostorCapturePart part;
    part.material = rn::add_graph_material(sh.renderer->materials(), sh.renderer->textures(), "capture-nothing", g, "capture-nothing", sg::default_material(g, "capture-nothing", "capture-nothing"), {}, sg::GenerateOptions{}, issues);
    JAGE_CHECK(part.material != 0xFFFFFFFFu);
    part.mesh = make_capture_box("line", -0.6f, 0.0f, 0.0f, 0.6f, 0.0f, 0.0f);
    a::ImpostorSettings s;
    s.frames = 4; s.frame_size = 32;
    a::ImpostorBlob blob;
    std::string error;
    JAGE_CHECK(!sh.renderer->capture_impostor(std::span<const rn::ImpostorCapturePart>(&part, 1), s, blob, error) && error.find("covered a texel") != std::string::npos);
    std::printf("    %s\n", error.c_str());
}

// Impostors made for a view that does not draw wait within what is free, and the rest is made once it draws.
JAGE_TEST(impostorgpu, a_view_that_does_not_draw_holds_a_bounded_share_of_impostors) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-bound", false);
    JAGE_CHECK(prop.ok && prop.add("Second", 5, 32) && prop.add("Third", 6, 32));
    if (!prop.ok) return;
    std::string error;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    rn::Renderer renderer(*sh.device);
    JAGE_CHECK(renderer.init(error));
    const jage::test::FreeMemory none(1);
    renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
    rn::ImpostorsBeside& beside = *renderer.impostors_beside();
    beside.source(db);
    JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.baked >= 1; }, false));
    p::sleep_ns(400'000'000);
    JAGE_CHECK(beside.work().baked == 1 && beside.work().bound == 0);
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 3; }) && beside.work().baked == 3 && beside.work().left == 0);
}

// Two views of one project that lack the same impostor make it once: the second finds the first one's in the cache.
JAGE_TEST(impostorgpu, two_views_make_an_impostor_once) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    for (const bool graph : {true, false}) {
        PropProject prop(graph ? "impostor-beside-two-graph" : "impostor-beside-two-lit", graph);
        JAGE_CHECK(prop.ok);
        if (!prop.ok) return;
        std::string error;
        const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
        JAGE_CHECK(db != nullptr);
        if (db == nullptr) return;
        rn::Renderer first(*sh.device), second(*sh.device);
        rn::ImpostorsBeside::hold(true);
        for (rn::Renderer* r : {&first, &second}) {
            JAGE_CHECK(r->init(error));
            r->set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(*r, prop.project));
            r->impostors_beside()->source(db);
            JAGE_CHECK(rn::bind_project_assets(*r, prop.project, *db, prop.doc, error));
            JAGE_CHECK(step_until(*r->impostors_beside(), [](const rn::ImpostorWork& w) { return w.left == 1; }));
        }
        rn::ImpostorsBeside::hold(false);
        std::uint64_t made = 0;
        for (rn::Renderer* r : {&first, &second}) {
            JAGE_CHECK(step_until(*r->impostors_beside(), [](const rn::ImpostorWork& w) { return w.bound == 1; }) && r->impostor_bound(prop.key));
            made += r->impostors_beside()->work().baked;
        }
        JAGE_CHECK(made == 1);
    }
}

// A capture runs on through a change of something else, stops for one of its own sources and is made of the new ones; one its scene drops is not made.
JAGE_TEST(impostorgpu, a_capture_stops_only_for_a_change_of_its_own) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-other", true);
    JAGE_CHECK(prop.ok);
    if (!prop.ok) return;
    std::string error;
    std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    rn::Renderer renderer(*sh.device);
    JAGE_CHECK(renderer.init(error));
    renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
    rn::ImpostorsBeside& beside = *renderer.impostors_beside();
    beside.source(db);
    rn::ImpostorsBeside::hold(true);
    JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.left == 1 && w.loading == 0; }));
    p::sleep_ns(300'000'000);  // the capture begins and waits at its first view
    JAGE_CHECK(p::write_text(p::join(prop.tmp.path(), "assets/materials/other.material.json"), R"({"format": "jage-material", "version": 2, "name": "other", "shader": "Lit", "properties": {}})" "\n"));
    db = opened(prop.tmp.path());
    beside.source(db);
    p::sleep_ns(300'000'000);
    JAGE_CHECK(beside.work().stopped == 0 && beside.work().left == 1);
    JAGE_CHECK(prop.paint(true, "0.8, 0.1, 0.1"));
    db = opened(prop.tmp.path());
    beside.source(db);
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.stopped == 1 && w.left == 1; }));
    // the scene asks for another grid instead: the one it asked for before ends
    p::sleep_ns(300'000'000);
    for (const jage::scene::LocalId id : prop.doc.all())
        if (jage::scene::Entity* e = prop.doc.find(id); e != nullptr && e->name == "Prop") e->components.erase("Impostor");
    JAGE_CHECK(prop.add("Prop again", 5, 32) && rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.stopped == 2 && w.left == 1; }));
    rn::ImpostorsBeside::hold(false);
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 1; }) && !renderer.impostor_bound(prop.key));
    const rn::ImpostorWork end = beside.work();
    JAGE_CHECK(end.captured == 1 && end.stopped == 2 && end.refused == 0 && end.left == 0);
}

// Bug: an impostor waiting for its turn when its chunk left stayed counted for good, and what waits for none left waited on.
JAGE_TEST(impostorgpu, an_impostor_whose_mesh_went_is_not_waited_for) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-gone", true);
    JAGE_CHECK(prop.ok && prop.add("Second", 5, 32) && prop.add("Third", 6, 32));
    std::string error;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (!prop.ok || db == nullptr) return;
    rn::Renderer renderer(*sh.device);
    JAGE_CHECK(renderer.init(error));
    renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
    rn::ImpostorsBeside& beside = *renderer.impostors_beside();
    beside.source(db);
    rn::ImpostorsBeside::hold(true);
    JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error, nullptr, rn::Renderer::AssetOwner::Scenes));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.left == 3 && w.loading == 0 && w.steps != 0; }));  // one in the making and held, two behind it
    renderer.release_unused_assets(jage::scene::AssetUsers(std::vector<std::uint64_t>{prop.mesh}));
    jage::ecs::World world;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = 32;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error) && !renderer.asset_bound_now(prop.mesh));  // the frame's start frees it
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.stopped == 1; }));
    const rn::ImpostorWork gone = beside.work();
    std::printf("    left %u, loading %u, stopped %llu\n", gone.left, gone.loading, static_cast<unsigned long long>(gone.stopped));
    JAGE_CHECK(gone.left == 0 && gone.loading == 0 && gone.bound == 0);
    rn::ImpostorsBeside::hold(false);
}

// A person's Cancel ends a capture for every view of the program until one of its sources changes.
JAGE_TEST(impostorgpu, a_cancelled_capture_is_not_begun_again_until_its_sources_change) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-cancel", true);
    JAGE_CHECK(prop.ok && prop.paint(true, "0.1, 0.1, 0.8"));  // cancelled for the whole process: no other test's prop has this colour
    if (!prop.ok) return;
    std::string error;
    std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    rn::Renderer renderer(*sh.device), other(*sh.device);
    JAGE_CHECK(renderer.init(error) && other.init(error));
    for (rn::Renderer* r : {&renderer, &other}) {
        r->set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(*r, prop.project));
        r->impostors_beside()->source(db);
    }
    rn::ImpostorsBeside& beside = *renderer.impostors_beside();
    rn::ImpostorsBeside& second = *other.impostors_beside();
    rn::ImpostorsBeside::hold(true);
    JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error) && rn::bind_project_assets(other, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.left == 1; }) && step_until(second, [](const rn::ImpostorWork& w) { return w.left == 1; }));
    std::uint64_t begun = 0;
    JAGE_CHECK(step_until(beside, [&](const rn::ImpostorWork&) {
        for (const jage::core::WorkState& w : jage::core::running_work()) if (w.title == "Bake impostors" && w.cancellable && w.total == 1) begun = w.id;
        return begun != 0;
    }));
    JAGE_CHECK(jage::core::cancel_work(begun));
    rn::ImpostorsBeside::hold(false);
    const auto given_up = [](const rn::ImpostorWork& w) { return w.refused == 1 && w.left == 0 && w.loading == 0; };
    JAGE_CHECK(step_until(beside, given_up) && step_until(second, given_up));
    // another asset changes: it is asked for again and still not begun
    beside.source(db);
    p::sleep_ns(300'000'000);
    JAGE_CHECK(step_until(beside, given_up) && beside.work().captured == 0 && second.work().captured == 0 && !renderer.impostor_bound(prop.key));
    JAGE_CHECK(prop.paint(true, "0.8, 0.1, 0.1"));
    db = opened(prop.tmp.path());
    beside.source(db);
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 1 && w.refused == 0; }) && beside.work().captured == 1 && renderer.impostor_bound(prop.key));
}

// A view closes while its capture is in the middle of a step: its renderer goes at once, the capture ends on its own.
JAGE_TEST(impostorgpu, a_view_that_closes_waits_for_no_capture) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    PropProject prop("impostor-beside-close", true);
    JAGE_CHECK(prop.ok);
    if (!prop.ok) return;
    std::string error;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    auto renderer = std::make_unique<rn::Renderer>(*sh.device);
    JAGE_CHECK(renderer->init(error));
    const auto beside = std::make_shared<rn::ImpostorsBeside>(*renderer, prop.project);
    renderer->set_impostors_beside(beside);
    beside->source(db);
    rn::ImpostorsBeside::hold(true, true);
    JAGE_CHECK(rn::bind_project_assets(*renderer, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(*beside, [](const rn::ImpostorWork& w) { return w.left == 1 && w.loading == 0; }));
    p::sleep_ns(300'000'000);  // the capture begins and is held in a step
    // only this lets the capture go on: a renderer that waited for it would go after it
    std::atomic<bool> released{false};
    std::thread release([&] { p::sleep_ns(3'000'000'000); released.store(true); rn::ImpostorsBeside::hold(false); });
    beside->close();
    renderer.reset();
    JAGE_CHECK(!released.load() && !beside->closed());
    release.join();
    rn::ImpostorsBeside::finish_closed();
    JAGE_CHECK(step_until(*beside, [&](const rn::ImpostorWork&) { return beside->closed(); }, false) && beside->work().captured == 0);
}

#ifdef __APPLE__
// A capture device that refuses its work is opened anew once; refused again, the meshes keep drawing until the sources change.
JAGE_TEST(impostorgpu, a_capture_beside_the_frames_is_tried_once_more_on_a_new_device) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostors beside the frames")) return;
    if (sh.device->capabilities().backend != jage::rhi::Backend::Metal) return;
    PropProject prop("impostor-beside-refused", true);
    JAGE_CHECK(prop.ok);
    if (!prop.ok) return;
    std::string error;
    const std::shared_ptr<a::Database> db = opened(prop.tmp.path());
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    rn::Renderer renderer(*sh.device);
    JAGE_CHECK(renderer.init(error));
    renderer.set_impostors_beside(std::make_shared<rn::ImpostorsBeside>(renderer, prop.project));
    rn::ImpostorsBeside& beside = *renderer.impostors_beside();
    beside.source(db);
    rn::ImpostorsBeside::hold(true);
    JAGE_CHECK(rn::bind_project_assets(renderer, prop.project, *db, prop.doc, error));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.left == 1; }));
    jage::rhi::metal_faults::refuse_submits(1'000'000);
    rn::ImpostorsBeside::hold(false);
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.refused == 1; }, false));
    JAGE_CHECK(beside.work().captured == 0 && beside.work().left == 0 && !renderer.impostor_bound(prop.key));
    // one refused submit costs the first try alone
    jage::rhi::metal_faults::refuse_submits(1);
    beside.source(opened(prop.tmp.path()));
    JAGE_CHECK(step_until(beside, [](const rn::ImpostorWork& w) { return w.bound == 1; }) && beside.work().captured == 1 && beside.work().refused == 0);
}
#endif

// A shader-graph .impcap capture path and header hash are independent of fp_config_id while cache/derived keys stay salted.
JAGE_TEST(impostorgpu, a_capture_path_is_independent_of_fp_config_while_derivation_stays_salted) {
    Shared& sh = shared();
    if (!jage::test::require_graphics_device(sh.renderer, "impostor capture fp_config")) return;
    rn::Renderer& renderer = *sh.renderer;
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;

    const jage::test::TempDir dir_tmp("impostor-cap-fpconfig", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir, "ImpostorCapFpConfig", error));
    const std::string models = p::join(dir, "assets/models");
    JAGE_CHECK(p::create_directories(models) && p::create_directories(p::join(dir, "assets/graphs")) && p::create_directories(p::join(dir, "assets/materials")));
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/" + f, bytes) && p::write_file(p::join(models, f), bytes));
    }
    sg::Graph g = sg::new_graph("cap-fp-prop", sg::TargetMaterial::Lit);
    const std::string b_base = find_or_add_sg_block(g, "SurfaceDescription.BaseColor", error);
    JAGE_CHECK(!b_base.empty());
    JAGE_CHECK(p::write_text(p::join(dir, "assets/graphs/prop.shadergraph.json"), g.write() + "\n"));
    const json::Value mat_val = sg::default_material(g, "graphs/prop.shadergraph.json", "prop");
    JAGE_CHECK(p::write_text(p::join(dir, "assets/materials/prop.material.json"), json::write(mat_val) + "\n"));

    std::string mesh_id, mat_id;
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        for (const a::AssetRecord& r : db.records()) {
            for (const a::SubAsset& s : r.subassets) if (s.name == "mesh:Cube") mesh_id = s.id.str();
            if (r.path == "materials/prop.material.json") mat_id = r.id.str();
        }
        JAGE_CHECK(db.save() && db.save_manifest());
    }
    JAGE_CHECK(!mesh_id.empty() && !mat_id.empty());

    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(scene_dir(project, "main"), issues));
    jage::scene::Entity& e = doc.create("Prop", {});
    json::Value tr, mr, imp;
    json::ParseError perr;
    JAGE_CHECK(json::parse(R"({ "position": [0, 0.5, -30], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, perr));
    JAGE_CHECK(json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mat_id + "\" }", mr, perr));
    JAGE_CHECK(json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, perr));
    e.components["Transform"] = tr;
    e.components["MeshRenderer"] = mr;
    e.components["Impostor"] = imp;
    JAGE_CHECK(doc.save());

    a::Database db_a(dir);
    JAGE_CHECK(db_a.open());
    db_a.derivations().set_manifest_fp_config("macos-arm64-clang");

    const rn::RenderSettings rs = rn::test_scene_settings();
    std::vector<rn::ProjectImpostor> cap_a, baked_a, baked_b;
    const bool cap_ok = rn::capture_project_impostors(&renderer, project, db_a, doc, rs, "", true, cap_a, error);
    if (!cap_ok) std::printf("    capture error: %s\n", error.c_str());
    JAGE_CHECK(cap_ok && cap_a.size() == 1 && !cap_a[0].capture_path.empty());
    if (!cap_a.empty()) JAGE_CHECK(p::exists(p::join(dir, cap_a[0].capture_path)));

    a::Database db_b(dir);
    JAGE_CHECK(db_b.open());
    db_b.derivations().set_manifest_fp_config("windows-x86_64-clangcl");
    std::string err_a, err_b;
    const bool ok_a = rn::derive_project_impostors(project, db_a, doc, rs, "desktop", baked_a, err_a, rn::ImpostorDerivation{.capture = false});
    const bool ok_b = rn::derive_project_impostors(project, db_b, doc, rs, "desktop", baked_b, err_b, rn::ImpostorDerivation{.capture = false});
    std::printf("    impcap fp_config: ok_a=%d ok_b=%d cap_a=%s cap_b=%s err_b=%s\n",
                ok_a ? 1 : 0, ok_b ? 1 : 0,
                baked_a.empty() ? "" : baked_a[0].capture_path.c_str(),
                baked_b.empty() ? "" : baked_b[0].capture_path.c_str(),
                err_b.c_str());
    JAGE_CHECK(ok_a && ok_b && baked_a.size() == 1 && baked_b.size() == 1);
    if (cap_a.empty() || baked_a.empty() || baked_b.empty()) return;
    JAGE_CHECK(baked_a[0].capture_path == cap_a[0].capture_path);
    JAGE_CHECK(baked_b[0].capture_path == cap_a[0].capture_path);
    JAGE_CHECK(!(baked_a[0].derivation == baked_b[0].derivation));
    JAGE_CHECK(!(baked_a[0].packed_derivation == baked_b[0].packed_derivation));
}

// Impostor bake resolves a material referenced by its manifest alias id and a sprite sub-asset texture referenced by id.
JAGE_TEST(impostor, impostor_bake_resolves_material_alias_and_sprite_subasset_texture_by_id) {
    const jage::test::TempDir dir_tmp("impostor-alias-subasset", false);
    const std::string& dir = dir_tmp.path();
    std::string error;
    {
        jage::scene::Project created;
        JAGE_CHECK(jage::scene::Project::create(dir, "impostor-alias-subasset", error) && created.open(dir, error));
    }
    const std::string assets_dir = p::join(dir, "assets");
    JAGE_CHECK(p::create_directories(p::join(assets_dir, "models")) &&
               p::create_directories(p::join(assets_dir, "textures")) &&
               p::create_directories(p::join(assets_dir, "materials")));
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(std::string(JAGE_ASSET_FIXTURES) + "/model/scene.glb", glb));
    JAGE_CHECK(p::write_file(p::join(assets_dir, "models/prop.glb"), glb));
    a::Image img;
    img.width = img.height = 64;
    img.pixels.assign(64 * 64 * 4, 190);
    const std::string sheet = p::join(assets_dir, "textures/sheet.png");
    JAGE_CHECK(p::write_file(sheet, a::encode_png(img)) && p::set_modified_time(sheet, (p::wall_ns() / 1'000'000'000 - 86400) * 1'000'000'000));

    std::string mesh_id, mat_id_direct;
    const a::AssetId mat_alias_id{0x5555666677778888ULL};
    {
        a::Database db(dir);
        JAGE_CHECK(db.open());
        db.scan();
        const auto rec_sheet = db.find_path("textures/sheet.png");
        JAGE_CHECK(rec_sheet != nullptr);
        if (!rec_sheet) return;
        jage::core::json::Value settings;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse("{\"sprite_mode\": \"multiple\", \"sprites\": [{\"name\": \"tile\", \"rect\": [0, 0, 32, 32]}]}", settings, pe));
        JAGE_CHECK(db.set_entry_settings(rec_sheet->id, std::move(settings)) && db.save_manifest());
        db.scan();
        const auto rec_sheet2 = db.find_path("textures/sheet.png");
        JAGE_CHECK(rec_sheet2 != nullptr);
        if (!rec_sheet2) return;
        a::AssetId sprite_sub_id{};
        for (const a::SubAsset& sa : rec_sheet2->subassets) if (sa.name == "sprite:tile") sprite_sub_id = sa.id;
        JAGE_CHECK(sprite_sub_id.valid());
        if (!sprite_sub_id.valid()) return;

        rn::MaterialAsset mat;
        mat.shader = "Lit";
        mat.textures["_BaseMap"] = sprite_sub_id.str();
        JAGE_CHECK(p::write_text(p::join(assets_dir, "materials/m.material.json"), jage::core::json::write(mat.to_json())));
        db.scan();
        const auto rec_model = db.find_path("models/prop.glb");
        const auto rec_mat = db.find_path("materials/m.material.json");
        JAGE_CHECK(rec_model && rec_mat);
        if (!rec_model || !rec_mat) return;
        mesh_id = rec_model->id.str();
        mat_id_direct = rec_mat->id.str();
        JAGE_CHECK(db.set_entry_import(rec_mat->id, jage::core::json::Value(), {a::SubAssetAlias{"old_m", mat_alias_id, ""}}) && db.save() && db.save_manifest());
    }

    jage::scene::Project project;
    JAGE_CHECK(project.open(dir, error));
    jage::scene::Document doc_alias, doc_direct;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc_alias.load(scene_dir(project, "main"), issues) && doc_direct.load(scene_dir(project, "main"), issues));
    auto add_prop = [&](jage::scene::Document& d, const std::string& mid) {
        jage::scene::Entity& e = d.create("Prop", {});
        jage::core::json::Value tr, mr, imp;
        jage::core::json::ParseError pe;
        JAGE_CHECK(jage::core::json::parse(R"({ "position": [0, 0.5, -30], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1] })", tr, pe));
        JAGE_CHECK(jage::core::json::parse("{ \"mesh\": \"" + mesh_id + "\", \"material\": \"" + mid + "\" }", mr, pe));
        JAGE_CHECK(jage::core::json::parse(R"({ "layout": "Hemisphere", "screen_fraction": 0.5, "frames": 4, "frame_size": 32 })", imp, pe));
        e.components["Transform"] = tr;
        e.components["MeshRenderer"] = mr;
        e.components["Impostor"] = imp;
    };
    add_prop(doc_alias, mat_alias_id.str());
    add_prop(doc_direct, mat_id_direct);

    a::Database db(dir);
    JAGE_CHECK(db.open());
    const rn::RenderSettings rs = rn::test_scene_settings();
    std::vector<rn::ProjectImpostor> cap_alias, cap_direct;
    std::string err_alias, err_direct;
    JAGE_CHECK(rn::derive_project_impostors(project, db, doc_alias, rs, "desktop", cap_alias, err_alias));
    const std::uint64_t hashed = rn::impostor_files_hashed();
    JAGE_CHECK(rn::derive_project_impostors(project, db, doc_direct, rs, "desktop", cap_direct, err_direct));
    JAGE_CHECK(cap_alias.size() == 1 && cap_direct.size() == 1 && cap_alias[0].derivation == cap_direct[0].derivation);
    // the index vouches for the sheet: its hash is the record's
    JAGE_CHECK(rn::impostor_files_hashed() == hashed);
    const auto& srcs = cap_alias[0].sources;
    JAGE_CHECK(std::find(srcs.begin(), srcs.end(), "textures/sheet.png") != srcs.end() &&
               std::find(srcs.begin(), srcs.end(), "materials/m.material.json") != srcs.end());
}
