// The camera's mip bias on every material path but the terrain's, which terrain.render.height_blend holds (manual 15).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;
namespace sg = jage::shadergraph;
namespace json = jage::core::json;
namespace ecs = jage::ecs;

namespace {

constexpr std::uint32_t kWidth = 480, kHeight = 270;
constexpr float kDistance = 8.0f, kSide = 1.5f;

json::Value setting(std::string_view key, json::Value v) { json::Object o; o.emplace_back(std::string(key), std::move(v)); return json::Value(std::move(o)); }
json::Value pair_of(float x, float y) { json::Array a; a.push_back(sg::float_value(x)); a.push_back(sg::float_value(y)); return json::Value(std::move(a)); }

// A 256 texel chain of plain greys, one a level: a pixel's grey names the level it read. `shift` levels finer each holds its neighbour's grey.
std::vector<jage::assets::Image> ladder(std::uint32_t shift) {
    std::vector<jage::assets::Image> mips;
    for (std::uint32_t level = 0; level < 9; ++level) {
        jage::assets::Image img;
        img.width = img.height = 256u >> level;
        img.format = jage::assets::PixelFormat::RGBA8;
        img.srgb = true;
        const auto grey = static_cast<std::uint8_t>(250u - 28u * (level > shift ? level - shift : 0u));
        img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, grey);
        for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
        mips.push_back(std::move(img));
    }
    return mips;
}
jage::assets::Image checker() {
    jage::assets::Image img;
    img.width = img.height = 256; img.format = jage::assets::PixelFormat::RGBA8; img.srgb = true;
    img.pixels.resize(256u * 256u * 4u, 255);
    for (std::uint32_t y = 0; y < 256; ++y) for (std::uint32_t x = 0; x < 256; ++x)
        for (std::uint32_t c = 0; c < 3; ++c) img.pixels[(static_cast<std::size_t>(y) * 256 + x) * 4 + c] = ((x / 8) + (y / 8)) % 2 == 0 ? 30 : 220;
    return img;
}

enum Path : std::size_t { kUnlit, kMagnified, kStochastic, kParticles, kGraph, kGraphPlain, kGraphGradient, kGraphBias, kSprite, kDecal, kPaths };
constexpr const char* kNames[kPaths] = {"unlit", "magnified", "stochastic", "particles", "graph", "graph without the bias", "graph gradient", "graph bias", "sprite", "decal"};

// One facing square a path, five in a row: the footprint is one level all over a square.
struct Wall {
    ecs::World world;
    ecs::Entity camera{};
    std::uint64_t unlit = 0;  // the first square's material id
    static jage::schema::Vec3 centre(std::size_t path) {
        return {(static_cast<float>(path % 5) - 2.0f) * 1.9f, 2.0f - static_cast<float>(path / 5) * 1.9f, 0};
    }
};

struct Bench {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    std::uint32_t quad = 0;
    std::uint64_t next_id = 700000;
    std::vector<std::string> issues;

    bool open() {
        dev = jage::test::try_create_native_device("mip-bias-tests", true);
        if (!jage::test::require_graphics_device(dev, "mip bias")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        renderer = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { std::printf("    renderer: %s\n", error.c_str()); JAGE_CHECK(false); return false; }
        JAGE_CHECK(renderer->textures().add_mips("mip-bias/0", ladder(0)) != 0 && renderer->textures().add_mips("mip-bias/1", ladder(1)) != 0);
        const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
        const rn::ParticleQuad q = rn::make_particle_quad({0, 0, 0}, kSide, kSide, full, full, 0, white);
        quad = renderer->meshes().add_vertices("mip-bias/quad", q.vertices, q.indices);
        rn::DecalSettings ds;
        ds.technique = rn::DecalSettings::Technique::DBuffer;
        renderer->add_feature(std::make_unique<rn::DecalFeature>(ds));
        return true;
    }
    ~Bench() { renderer.reset(); if (jage::jobs::started()) jage::jobs::stop(); }

    static rn::MaterialTextureLoader loader() {
        return [](const std::string& reference, jage::assets::Image& out) { if (reference != "mip-bias/checker") return false; out = checker(); return true; };
    }
    std::uint32_t native(const std::string& key, const rn::MaterialAsset& a) { return rn::add_material_asset(renderer->materials(), renderer->textures(), key, a, loader(), issues); }
    std::uint32_t graph(const std::string& key, const std::string& texture, const char* mode, bool global_bias) {
        sg::Graph g = sg::new_graph("mip-bias", sg::TargetMaterial::Unlit);
        std::string error, property, property_node, sample;
        json::Object s;
        s.emplace_back("mip_mode", json::Value(mode));
        s.emplace_back("global_mip_bias", json::Value(global_bias));
        JAGE_CHECK(sg::set_target(g, "render_face", json::Value("both"), error) && sg::add_property(g, "texture2d", "Base", "_BaseTex", property, error));
        JAGE_CHECK(sg::add_node(g, "Property", 0, 0, setting("property", json::Value(property)), property_node, error) && sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(std::move(s)), sample, error));
        JAGE_CHECK(sg::connect(g, property_node, 0, sample, 1, error));
        // the square's own uv step a pixel, so the gradients ask the level the derivatives would
        const float step = 1.0f / (kSide * 0.5f * static_cast<float>(kHeight) / (std::tan(0.5235988f) * kDistance));
        if (std::string_view(mode) == "gradient") JAGE_CHECK(sg::set_input(g, sample, 10, pair_of(step, 0), error) && sg::set_input(g, sample, 11, pair_of(0, step), error));
        if (std::string_view(mode) == "bias") JAGE_CHECK(sg::set_input(g, sample, 8, sg::float_value(1.0f), error));
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, sample, 0, b, 0, error));
        if (!error.empty()) std::printf("    graph %s: %s\n", mode, error.c_str());
        json::Value m = sg::default_material(g, key, key);
        m.set("textures", setting("_BaseTex", json::Value(texture)));
        return rn::add_graph_material(renderer->materials(), renderer->textures(), key, g, key, m, loader(), sg::GenerateOptions{}, issues);
    }
    void square(Wall& w, std::size_t path, std::uint32_t material) {
        const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const ecs::Entity e = w.world.create(types);
        w.world.get<jage::scene::Transform>(e)->position = Wall::centre(path);
        rn::MeshRenderer* mr = w.world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->shadow_casting_mode = rn::ShadowCastingMode::Off;
        renderer->bind_mesh(mr->mesh.id, quad);
        renderer->bind_material(mr->material.id, material);
        if (path == kUnlit) w.unlit = mr->material.id;
    }
    void build(Wall& w, const std::string& texture) {
        const ecs::TypeId cam_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Camera>()};
        w.camera = w.world.create(cam_t);
        w.world.get<jage::scene::Transform>(w.camera)->position = {0, 0, kDistance};
        rn::Camera* c = w.world.get<rn::Camera>(w.camera);
        c->fov = 60; c->near_plane = 0.1f; c->far_plane = 100; c->msaa = 1;
        c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        const ecs::TypeId light_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::Light>()};
        const ecs::Entity light = w.world.create(light_t);
        rn::Light* sun = w.world.get<rn::Light>(light);
        sun->kind = rn::LightKind::Directional; sun->shadows = false;
        rn::set_reference_intensity(*sun, 1.0f);

        rn::MaterialAsset a;
        a.shader = "Unlit";
        a.surface.base_color = {1, 1, 1, 1};
        a.textures["_BaseMap"] = texture;
        square(w, kUnlit, native(texture + "/unlit", a));
        a.surface.base_map_st = {0.2f, 0.2f, 0, 0};
        square(w, kMagnified, native(texture + "/magnified", a));
        a.surface.base_map_st = {1, 1, 0, 0};
        a.shader = "Lit";
        a.surface.smoothness = 0;
        a.surface.stochastic.enabled = true;
        square(w, kStochastic, native(texture + "/stochastic", a));
        rn::MaterialAsset p;
        p.shader = "ParticlesUnlit";
        p.textures["_BaseMap"] = texture;
        square(w, kParticles, native(texture + "/particles", p));
        square(w, kGraph, graph(texture + "/graph", texture, "standard", true));
        square(w, kGraphPlain, graph(texture + "/graph-plain", texture, "standard", false));
        square(w, kGraphGradient, graph(texture + "/graph-gradient", texture, "gradient", true));
        square(w, kGraphBias, graph(texture + "/graph-bias", texture, "bias", true));

        const std::uint16_t no_border[4] = {0, 0, 0, 0};
        const std::uint64_t sprite = renderer->create_sprite(texture, jage::assets::SpriteRect{0, 0, 256, 256}, {0.5f, 0.5f}, 256.0f / kSide, no_border);
        JAGE_CHECK(sprite != 0);
        const ecs::TypeId sprite_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::SpriteRenderer>()};
        const ecs::Entity s = w.world.create(sprite_t);
        w.world.get<jage::scene::Transform>(s)->position = Wall::centre(kSprite);
        w.world.get<rn::SpriteRenderer>(s)->sprite.id = sprite;

        rn::MaterialAsset white;
        white.shader = "Unlit";
        white.surface.base_color = {1, 1, 1, 1};
        square(w, kDecal, native("mip-bias/white", white));
        rn::MaterialAsset decal;
        decal.shader = "Decal"; decal.decal.affects_normal = false;
        decal.textures["Base_Map"] = texture;
        const ecs::TypeId decal_t[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::DecalProjector>()};
        const ecs::Entity d = w.world.create(decal_t);
        jage::schema::Vec3 at = Wall::centre(kDecal);
        at.z += 0.5f;
        w.world.get<jage::scene::Transform>(d)->position = at;  // it projects along -z onto the square
        rn::DecalProjector* projector = w.world.get<rn::DecalProjector>(d);
        projector->size = {kSide, kSide, 1};
        projector->material.id = next_id++;
        renderer->bind_decal_material(projector->material.id, rn::add_decal_material_asset(renderer->decal_materials(), renderer->textures(), texture + "/decal", decal, loader(), issues));

        for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
        JAGE_CHECK(issues.empty());
    }
    // the middle of every square: its mean level (0 to 255)
    struct Reading { std::array<double, kPaths> level{}; };
    Reading draw(Wall& w, const rn::RenderSettings& settings, int frames = 1) {
        Reading r;
        std::vector<float> px;
        std::string error;
        for (int f = 0; f < frames; ++f) { w.world.advance_tick(); JAGE_CHECK(renderer->render_to_float(w.world, settings, px, error)); }
        const double focal = 0.5 * static_cast<double>(kHeight) / std::tan(0.5235988);
        for (std::size_t p = 0; p < kPaths; ++p) {
            const jage::schema::Vec3 c = Wall::centre(p);
            const int x = static_cast<int>(0.5 * kWidth + static_cast<double>(c.x) * focal / static_cast<double>(kDistance)), y = static_cast<int>(0.5 * kHeight - static_cast<double>(c.y) * focal / static_cast<double>(kDistance));
            double sum = 0;
            int n = 0;
            for (int j = -8; j < 8; ++j) for (int i = -8; i < 8; ++i) {
                const std::size_t at = (static_cast<std::size_t>(y + j) * kWidth + static_cast<std::size_t>(x + i)) * 4;
                sum += rn::aa_level(static_cast<double>(px[at + 1])); ++n;
            }
            r.level[p] = sum / n;
        }
        return r;
    }
};

rn::RenderSettings still_settings() {
    rn::RenderSettings s = rn::aa_scene_settings(kWidth, kHeight);
    s.shadows = false;
    s.render_scale_filter = rn::RenderScaleFilter::Bilinear;
    return s;
}

void print(const char* what, const Bench::Reading& r) {
    std::printf("    %s:", what);
    for (std::size_t p = 0; p < kPaths; ++p) std::printf(" %s %.1f,", kNames[p], r.level[p]);
    std::printf("\n");
}

}  // namespace

// One level finer: every path's square of the plain chain reads what the chain moved by a level gives unbiased, the level 0 end included.
JAGE_TEST(mip_bias, a_reduced_scale_and_the_temporal_method_read_finer_levels_on_every_material_path) {
    Bench b;
    if (!b.open()) return;
    Wall plain, moved;
    b.build(plain, "mip-bias/0");
    b.build(moved, "mip-bias/1");
    rn::RenderSettings s = still_settings();
    s.mip_bias = 0;
    (void)b.draw(plain, s);  // the pipelines' first frame
    const Bench::Reading none = b.draw(plain, s), wanted = b.draw(moved, s);
    s.mip_bias = -1;
    const Bench::Reading finer = b.draw(plain, s);
    JAGE_CHECK(b.renderer->texture_lod_bias() == -1.0f);
    print("no bias", none);
    print("a level finer", finer);
    print("the chain moved by a level", wanted);
    for (std::size_t p = 0; p < kPaths; ++p) {
        if (p == kGraphPlain) { JAGE_CHECK(std::fabs(finer.level[p] - none.level[p]) <= 0.5); continue; }
        JAGE_CHECK(std::fabs(finer.level[p] - wanted.level[p]) <= 1.0);
        JAGE_CHECK(p == kMagnified ? std::fabs(finer.level[p] - none.level[p]) <= 0.5 : finer.level[p] >= none.level[p] + 15.0);  // magnified reads level 0 either way
    }

    // half the size with the bias derived: the levels of the full-size frame
    s.mip_bias = rn::kMipBiasAuto;
    s.render_scale = 0.5f;
    const Bench::Reading scaled = b.draw(plain, s);
    print("half the size", scaled);
    JAGE_CHECK(std::fabs(b.renderer->texture_lod_bias() + 1.0f) <= 0.01f);
    for (std::size_t p = 0; p < kPaths; ++p) if (p != kGraphPlain && p != kGraphGradient) JAGE_CHECK(std::fabs(scaled.level[p] - none.level[p]) <= 1.5);
    JAGE_CHECK(scaled.level[kGraphPlain] <= none.level[kGraphPlain] - 15.0);

    // the temporal method's own share, and off again: the first frame's levels
    s.render_scale = 1;
    if (!rn::refusal_test::skips(*b.dev, "aa.method")) {
        s.aa_method = rn::AaMethod::Temporal;
        (void)b.draw(plain, s, 4);
        JAGE_CHECK(b.renderer->texture_lod_bias() == rn::kTemporalMipBias && b.renderer->stats().texture_lod_bias == rn::kTemporalMipBias);
        s.aa_method = rn::AaMethod::None;
    }
    const Bench::Reading again = b.draw(plain, s);
    JAGE_CHECK(b.renderer->texture_lod_bias() == 0.0f);
    for (std::size_t p = 0; p < kPaths; ++p) JAGE_CHECK(std::fabs(again.level[p] - none.level[p]) <= 0.01);
}

// The bias comes on top of a texture's own and never replaces it, where the device's samplers have one.
JAGE_TEST(mip_bias, a_textures_own_bias_stays_under_the_cameras) {
    Bench b;
    if (!b.open()) return;
    if (!b.dev->capabilities().sampler_lod_bias) { std::printf("    skipped: the device's samplers take no bias\n"); return; }
    Wall w;
    b.build(w, "mip-bias/0");
    rn::MaterialAsset a;
    a.shader = "Unlit";
    a.textures["_BaseMap"] = "mip-bias/0";
    const rn::MaterialTextureImportLoader import = [](const std::string&, rn::MaterialTextureImport& out) { out.sampler.mip_bias = 1; return true; };
    const std::uint32_t biased = rn::add_material_asset(b.renderer->materials(), b.renderer->textures(), "mip-bias/authored", a, Bench::loader(), b.issues, {}, import);
    JAGE_CHECK(biased != 0 && b.issues.empty());
    rn::RenderSettings s = still_settings();
    s.mip_bias = 0;
    const Bench::Reading plain = b.draw(w, s);
    // the same square through the texture's own bias of one level
    b.renderer->bind_material(w.unlit, biased);
    const Bench::Reading authored = b.draw(w, s);
    s.mip_bias = -1;
    const Bench::Reading both = b.draw(w, s);
    std::printf("    unlit: plain %.1f, its own bias %.1f, with the camera's %.1f\n", plain.level[kUnlit], authored.level[kUnlit], both.level[kUnlit]);
    JAGE_CHECK(authored.level[kUnlit] <= plain.level[kUnlit] - 15.0 && std::fabs(both.level[kUnlit] - plain.level[kUnlit]) <= 1.0);
}

JAGE_TEST(mip_bias, the_key_and_the_derived_value) {
    rn::RenderSettings s;
    s.width = 1440; s.height = 810; s.display_width = 1920; s.display_height = 1080;
    using B = rn::UpscalerBackend;
    const float quarter = std::log2(0.75f);
    JAGE_CHECK(std::fabs(rn::mip_bias_of(s, false, B::None) - quarter) < 1e-6f && std::fabs(rn::mip_bias_of(s, true, B::None) - quarter - rn::kTemporalMipBias) < 1e-6f);
    JAGE_CHECK(rn::mip_bias_of(s, true, B::Fsr) == rn::upscaler_mip_bias(B::Fsr, 1440, 1920) && rn::mip_bias_of(s, false, B::Xess) == rn::upscaler_mip_bias(B::Xess, 1440, 1920));
    s.width = 240;
    JAGE_CHECK(rn::mip_bias_of(s, true, B::None) == rn::kMipBiasMin);
    s.width = 1920; s.display_width = 0;
    JAGE_CHECK(rn::mip_bias_of(s, false, B::None) == 0.0f);
    s.mip_bias = -0.75f;
    JAGE_CHECK(rn::mip_bias_of(s, true, B::Fsr) == -0.75f);

    json::Value value;
    std::string why;
    JAGE_CHECK(rn::quality_value("render.mip_bias", "auto", value, why) && value.as_string() == "auto");
    JAGE_CHECK(rn::quality_value("render.mip_bias", "-1.25", value, why) && value.is_number() && value.as_double() == -1.25);
    JAGE_CHECK(rn::quality_value("render.mip_bias", "0", value, why));
    for (const char* refused : {"0.5", "-2.5", "none", "auto|0"}) JAGE_CHECK(!rn::quality_value("render.mip_bias", refused, value, why));
}
