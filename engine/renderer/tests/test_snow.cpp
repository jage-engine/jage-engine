// The lying snow and the rain's wetness (manual 38) on the renderer's own surfaces: the frame override says what the world would. And the
// map from above (manual 15) that keeps it off covered places: `request_overhead` asks for it as the weather would.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;
namespace sg = jage::shadergraph;

namespace {
// content that holds one of these brings the forms with the lying snow or the wet ones, as Snow and Wetness do in a game
constexpr std::string_view kSnowy = "SnowTestSnow", kRainy = "SnowTestRain";
[[maybe_unused]] const bool g_census = (rn::register_form_census([](rn::Renderer& r) { r.census_lying_snow(); }, {kSnowy}), rn::register_form_census([](rn::Renderer& r) { r.census_wet_surfaces(); }, {kRainy}), true);
rn::ShaderCensus game_with(std::initializer_list<std::string_view> components, bool known = true) {
    rn::ShaderCensus c;
    c.content_known = known;
    for (const std::string_view name : components) c.content_components.emplace(name);
    return c;
}
// the Lit forward fragments a census asks: bare, under snow, wet, both
std::array<std::size_t, 4> lit_forms(rn::Renderer& r, const rn::RenderSettings& s, const rn::ShaderCensus& census) {
    const jage::test::TempDir folder("snow-census");
    const std::string log = folder.child("requests.txt");
    jage::shaders::set_request_log(log);
    JAGE_CHECK(r.census(s, census) > 0);
    jage::shaders::set_request_log("");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log, text));
    std::array<std::size_t, 4> n{};
    for (std::size_t at = text.find("\tfsLit<"); at != std::string::npos; at = text.find("\tfsLit<", at + 1)) {
        const std::string line = text.substr(at, text.find('\n', at) - at);
        ++n[(line.find("JAGE_SNOW=1") != std::string::npos ? 1u : 0u) + (line.find("JAGE_WET=1") != std::string::npos ? 2u : 0u)];
    }
    return n;
}

jage::assets::Image texture(std::uint32_t side, bool srgb, std::array<std::uint8_t, 4> (*texel)(std::uint32_t x, std::uint32_t y)) {
    jage::assets::Image i;
    i.width = i.height = side;
    i.format = jage::assets::PixelFormat::RGBA8;
    i.srgb = srgb;
    for (std::uint32_t y = 0; y < side; ++y) for (std::uint32_t x = 0; x < side; ++x) for (const std::uint8_t v : texel(x, y)) i.pixels.push_back(v);
    return i;
}
std::array<std::uint8_t, 4> bump(std::uint32_t x, std::uint32_t y) {
    const auto lean = [](std::uint32_t v) { return static_cast<std::uint8_t>(std::lround(127.5 + 70.0 * std::sin(static_cast<double>(v) * 6.283185307 / 16.0))); };
    return {lean(x), lean(y), 220, 255};
}

// One square of ground 64 m wide seen from straight above, under a sun or an overcast sky.
struct Ground {
    jage::jobs::ScopedStart jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("snow-tests", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera{}, plane{}, sun{}, sky{};
    std::map<std::string, jage::assets::Image> images;
    std::string error;
    int serial = 0;
    bool ok = false;

    Ground() {
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        const bool made = renderer->init(error);
        JAGE_CHECK(made);
        if (!made) return;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        camera = world.create<jage::scene::Transform, rn::Camera>();
        rn::Camera* c = world.get<rn::Camera>(camera);
        c->orthographic = true; c->near_plane = 0.1f; c->far_plane = 400; c->msaa = 1; c->main = true;
        c->clear_flags = rn::CameraClearFlags::SolidColor; c->clear_color = {0, 0, 0, 1};
        c->post_processing = false; c->exposure_mode = rn::ExposureMode::Fixed; c->ev100 = 15;
        world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        plane = world.create<jage::scene::Transform, rn::MeshRenderer>();
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(plane);
        mr->mesh.id = 386001; mr->material.id = 386002;
        renderer->bind_mesh(mr->mesh.id, renderer->meshes().add_primitive("snow/plane", rn::make_plane(64, 1)));
        sun = world.create<jage::scene::Transform, rn::Light>();
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; l->shadows = false;
        sky = world.create<jage::scene::Transform, rn::Environment>();
        rn::Environment* e = world.get<rn::Environment>(sky);
        e->ambient_mode = rn::AmbientMode::Trilight; e->reflection_intensity = 0;
        light(1, 0);
        ok = true;
    }
    // the sun's part and the overcast sky's, whose zenith is brightest and whose ground is dark
    void light(float direct, float overcast, float elevation = 60) {
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-elevation, 30, 0);
        rn::set_reference_intensity(*world.get<rn::Light>(sun), direct);
        rn::Environment* e = world.get<rn::Environment>(sky);
        e->ambient_sky_color = {overcast, overcast, overcast, 1};
        e->ambient_equator_color = {overcast * 0.35f, overcast * 0.35f, overcast * 0.35f, 1};
        e->ambient_ground_color = {overcast * 0.05f, overcast * 0.05f, overcast * 0.05f, 1};
    }
    void look(float x, float z, float half_height) {
        world.get<jage::scene::Transform>(camera)->position = {x, 60, z};
        world.get<rn::Camera>(camera)->ortho_size = half_height;
    }
    void stand(const jage::schema::Vec3& at, float tilt = 0, float scale = 1) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(plane);
        t->position = at; t->rotation = rn::quat_from_euler_degrees(tilt, 0, 0); t->scale = {scale, 1, scale};
    }
    // on faces up to 50 degrees steep, in a wind along no axis
    void snow(float amount, float height = -10, float band = 1) {
        rn::FrameOverride::LyingSnow& s = renderer->frame_override().snow;
        s.amount = amount; s.height = height; s.band = band;
        s.steepest = 0.6428f; s.whole = 0.7660f;
        s.towards[0] = 0.6f; s.towards[1] = 0.8f;
    }
    // the film on everything and the share of level ground under water
    void wet(float film, float share) {
        rn::FrameOverride::Wet& w = renderer->frame_override().wet;
        w.film = film; w.share = share;
    }
    // a block of `size` metres whose middle stands at `at`; Only shows nothing itself
    jage::ecs::Entity cover(const jage::schema::Vec3& at, const jage::schema::Vec3& size, rn::WeatherCover how) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = at; t->scale = size;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = 386003; mr->material.id = 386004; mr->weather_cover = how;
        renderer->bind_mesh(mr->mesh.id, renderer->meshes().add_primitive("snow/block", rn::make_cube(1)));
        renderer->bind_material(mr->material.id, surface(lit()));
        return e;
    }
    void above(float half_extent, bool readback = false) {
        renderer->request_overhead({.active = true, .half_extent = half_extent, .recentre = 8, .size = 512, .readback = readback});
    }
    void use(std::uint32_t material) { renderer->bind_material(386002, material); }
    std::uint32_t surface(const rn::MaterialAsset& a) {
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader load = [this](const std::string& ref, jage::assets::Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
        const std::uint32_t m = rn::add_material_asset(renderer->materials(), renderer->textures(), "snow/" + std::to_string(serial++), a, load, issues);
        JAGE_CHECK(issues.empty());
        return m;
    }
    static rn::MaterialAsset lit() {
        rn::MaterialAsset a;
        a.shader = "Lit";
        a.surface.base_color = {0.2f, 0.2f, 0.2f, 1};
        a.surface.smoothness = 0;
        a.surface.environment_reflections = false;
        return a;
    }
    static rn::RenderSettings settings(std::uint32_t side, bool shadows = false) {
        rn::RenderSettings s;
        s.width = s.height = side;
        s.msaa = 1;
        s.post = false;
        s.shadows = shadows;
        s.specular_aa = false;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        return s;
    }
    // the green of every pixel; the map from above needs `shadows`, which the scene's sun casts none of
    std::vector<float> shot(std::uint32_t side, bool shadows = false) { return shot(settings(side, shadows)); }
    std::vector<float> shot(const rn::RenderSettings& s) {
        world.advance_tick();
        std::vector<float> px, green;
        const bool drawn = renderer->render_to_float(world, s, px, error) && px.size() == std::size_t{s.width} * s.height * 4;
        if (!drawn) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(drawn);
        for (std::size_t i = 1; drawn && i < px.size(); i += 4) green.push_back(px[i]);
        return green;
    }
    bool draws_wet_form() const {
        return std::any_of(renderer->buckets().begin(), renderer->buckets().end(), [](const rn::Bucket& b) { return (b.variant & rn::Renderer::wet_bit(b.program)) != 0; });
    }
    // the materials of one grey ground: Lit, a shader graph, Terrain Lit
    std::array<std::uint32_t, 3> kinds() {
        images["ground"] = texture(4, false, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 4>{51, 51, 51, 0}; });
        images["control"] = texture(4, false, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 4>{255, 0, 0, 0}; });
        rn::MaterialAsset terrain;
        terrain.shader = "TerrainLit";
        terrain.terrain.terrain_size = {64, 64};
        rn::TerrainLayerProperties layer;
        layer.tile_size = {4, 4};
        terrain.terrain.layers.push_back(layer);
        terrain.textures["_Splat0"] = "ground";
        terrain.textures["_Control"] = "control";
        return {surface(lit()), graph(sg::new_graph("snowed", sg::TargetMaterial::Lit)), surface(terrain)};
    }
    std::uint32_t graph(const sg::Graph& of) {
        const std::string name = "snow/graph-" + std::to_string(serial++);
        std::vector<std::string> issues;
        const std::uint32_t m = rn::add_graph_material(renderer->materials(), renderer->textures(), name, of, name, sg::default_material(of, name, name), [](const std::string&, jage::assets::Image&) { return false; },
                                                       sg::GenerateOptions{}, issues);
        JAGE_CHECK(issues.empty());
        return m;
    }
    bool draws_snow_form() const {
        return std::any_of(renderer->buckets().begin(), renderer->buckets().end(), [](const rn::Bucket& b) { return (b.variant & rn::Renderer::snow_bit(b.program)) != 0; });
    }
};
double mean(const std::vector<float>& v) {
    double sum = 0;
    for (const float x : v) sum += static_cast<double>(x);
    return v.empty() ? 0 : sum / static_cast<double>(v.size());
}
// the root of the mean square of a pixel's difference over the mean of `a`: `a` against its own mean without `b`
double spread(const std::vector<float>& a, const std::vector<float>* b = nullptr) {
    const double m = mean(a);
    double sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) { const double d = static_cast<double>(a[i]) - (b != nullptr ? static_cast<double>((*b)[i]) : m); sum += d * d; }
    return a.empty() || !(m > 0) ? 0 : std::sqrt(sum / static_cast<double>(a.size())) / m;
}
// how far each pixel stands from the bare ground to the closed cover, lighter as snow or darker as water
std::vector<float> covers(const std::vector<float>& bare, const std::vector<float>& some, const std::vector<float>& closed) {
    std::vector<float> c(some.size());
    for (std::size_t i = 0; i < c.size(); ++i) {
        const float whole = closed[i] - bare[i];
        c[i] = std::fabs(whole) > 1e-6f ? (some[i] - bare[i]) / whole : 0.0f;
    }
    return c;
}
}  // namespace

JAGE_TEST(snow, lit_graph_and_terrain_surfaces_of_one_place_carry_the_same_patches) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    const std::array<std::uint32_t, 3> kinds = g.kinds();
    g.look(0, 0, 30);
    std::vector<float> patches[3], closed[3];
    for (std::size_t k = 0; k < kinds.size(); ++k) {
        g.use(kinds[k]);
        g.snow(0);
        const std::vector<float> bare = g.shot(256);
        g.snow(1);
        closed[k] = g.shot(256);
        g.snow(0.5f);
        patches[k] = covers(bare, g.shot(256), closed[k]);
        std::size_t other = 0;
        for (std::size_t i = 0; i < patches[k].size(); ++i) other += (patches[k][i] > 0.5f) != (patches[0][i] > 0.5f) ? 1u : 0u;
        const double apart = static_cast<double>(other) / static_cast<double>(std::max<std::size_t>(patches[k].size(), 1));
        std::printf("    surface %zu: half the snow covers %.3f, spread %.3f, %.4f of the pixels unlike Lit's; closed %.4f of Lit's picture apart\n", k, mean(patches[k]), spread(patches[k]), apart, spread(closed[k], &closed[0]));
        JAGE_CHECK(mean(patches[k]) > 0.3 && mean(patches[k]) < 0.7 && spread(patches[k]) > 0.4);
        JAGE_CHECK(apart < 0.05 && spread(closed[k], &closed[0]) < 0.03);
    }
    // a graph whose vertex stage can move the surface has no place in the world for a patch: it takes the mean
    sg::Graph moved = sg::new_graph("moved", sg::TargetMaterial::Lit);
    std::string position;
    JAGE_CHECK(sg::add_node(moved, "Position", 0, 0, jage::core::json::Value(jage::core::json::Object{}), position, g.error));
    for (const std::string& b : moved.vertex_blocks)
        if (moved.find_node(b)->setting("descriptor") == "VertexDescription.Position") JAGE_CHECK(sg::connect(moved, position, 0, b, 0, g.error));
    g.use(g.graph(moved));
    std::vector<float> pictures[3];
    for (int k = 0; k < 3; ++k) { g.snow(0.5f * static_cast<float>(k)); pictures[k] = g.shot(256); }
    const std::vector<float> even = covers(pictures[0], pictures[1], pictures[2]);
    std::printf("    a graph that can move its surface: half the snow covers %.3f, spread %.4f\n", mean(even), spread(even));
    JAGE_CHECK(mean(even) > 0.3 && mean(even) < 0.7 && spread(even) < 0.05);
}

JAGE_TEST(snow, a_world_without_snow_draws_no_snow_form_and_a_pack_without_it_leaves_the_ground_bare) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.look(0, 0, 8);
    g.use(g.surface(Ground::lit()));
    g.snow(0);
    const std::vector<float> plain = g.shot(64);
    JAGE_CHECK(!g.draws_snow_form() && mean(plain) > 0);
    // the first flake changes the form and not the picture
    g.snow(1e-6f);
    const std::vector<float> first = g.shot(64);
    std::printf("    the form with a trace of snow: %.6f of the picture apart\n", spread(plain, &first));
    JAGE_CHECK(g.draws_snow_form() && spread(plain, &first) < 1e-3);
    g.renderer->set_lying_snow_packed(false);
    g.snow(1);
    const std::vector<float> left_out = g.shot(64);
    JAGE_CHECK(!g.draws_snow_form() && spread(plain, &left_out) < 1e-6);
}

JAGE_TEST(snow, a_height_a_steep_face_and_a_refusing_material_keep_the_snow_off) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.look(0, 0, 30);
    rn::MaterialAsset refusing = Ground::lit();
    refusing.lying_snow = false;
    const std::uint32_t taking = g.surface(Ground::lit()), bare = g.surface(refusing);
    // the snow over the bare ground of one stand, under a line at 0 m that thins out over 10 m
    const auto over = [&](std::uint32_t material, float y, float tilt) {
        g.use(material);
        g.stand({0, y, 0}, tilt);
        g.snow(0);
        const double ground = mean(g.shot(64));
        g.snow(1, 0, 10);
        return mean(g.shot(64)) / std::max(ground, 1e-9);
    };
    const double level = over(taking, 0, 0), half_way = over(taking, -5, 0), below = over(taking, -10.5f, 0), steep = over(taking, 5, 60), refused = over(bare, 0, 0);
    std::printf("    snow over bare ground: level %.3f, half the band below %.3f, below the band %.4f, 60 degrees steep %.4f, refused %.4f\n", level, half_way, below, steep, refused);
    JAGE_CHECK(level > 2.5 && half_way > 1 + 0.2 * (level - 1) && half_way < 1 + 0.8 * (level - 1));
    JAGE_CHECK(std::fabs(below - 1) < 1e-3 && std::fabs(steep - 1) < 1e-3 && std::fabs(refused - 1) < 1e-3);
}

// Bug: a cover without the share of the relief a pixel shows whitened the distance, for its mean was not the amount.
JAGE_TEST(snow, the_covered_share_stays_when_a_pixel_outgrows_the_relief) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.stand({0, 0, 0}, 0, 9);
    g.look(0, 0, 256);
    g.light(1, 0, 90);
    g.use(g.surface(Ground::lit()));
    const auto covered = [&](float amount, std::uint32_t side) {
        double level[3];
        const float amounts[3] = {0, amount, 1};
        for (int k = 0; k < 3; ++k) { g.snow(amounts[k]); level[k] = mean(g.shot(side)); }
        return (level[1] - level[0]) / std::max(level[2] - level[0], 1e-9);
    };
    for (const float amount : {0.25f, 0.5f, 0.75f}) {
        const double near_view = covered(amount, 1024), far_view = covered(amount, 32);
        std::printf("    amount %.2f: %.3f covered at 0.5 m a pixel, %.3f at 16 m\n", static_cast<double>(amount), near_view, far_view);
        JAGE_CHECK(std::fabs(near_view - far_view) < 0.04 && std::fabs(far_view - static_cast<double>(amount)) < 0.04);
    }
}

JAGE_TEST(snow, a_moved_render_origin_leaves_the_snow_where_it_lay) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.use(g.surface(Ground::lit()));
    g.stand({1500, 0, -1500});
    g.snow(0.5f);
    g.look(1500, -1500, 16);
    const std::vector<float> before = g.shot(128);
    const float first = g.renderer->render_origin().x;
    g.look(2400, -2400, 16);
    (void)g.shot(128);
    g.look(1500, -1500, 16);
    const std::vector<float> after = g.shot(128);
    std::printf("    the origin at %.0f and %.0f m: %.5f of the picture apart, patches %.3f\n", static_cast<double>(first), static_cast<double>(g.renderer->render_origin().x), spread(before, &after), spread(before));
    JAGE_CHECK(g.renderer->render_origin().x != first && spread(before) > 0.2 && spread(before, &after) < 0.02);
}

// Bug: the snow's height, its relief and the puddles were laid out from the render origin, so a Flat world's origin move carried them along.
JAGE_TEST(snow, a_flat_origin_shift_leaves_the_snow_and_the_puddles_where_they_lay) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.use(g.surface(Ground::lit()));
    jage::scene::SceneOrigin* origin = g.world.get<jage::scene::SceneOrigin>(g.world.create<jage::scene::SceneOrigin>());
    origin->space = jage::scene::WorldSpace::Flat;
    const auto seen_from = [&](const jage::schema::Vec3d& at) {
        origin->ecef = {at.x, at.y, at.z};
        const float x = static_cast<float>(-at.x), y = static_cast<float>(-at.y), z = static_cast<float>(-at.z);
        g.stand({x, y, z});
        g.look(x, z, 16);
        g.world.get<jage::scene::Transform>(g.camera)->position.y += y;
        return g.shot(128);
    };
    for (const bool wet : {false, true}) {
        if (wet) { g.snow(0); g.wet(0.6f, 0.4f); } else g.snow(0.8f, 1.0f, 4.0f);
        const std::vector<float> before = seen_from({0, 0, 0}), after = seen_from({517, 40, -313});
        std::printf("    %s: %.5f of the picture apart, patches %.3f\n", wet ? "puddles" : "snow", spread(before, &after), spread(before));
        JAGE_CHECK(spread(before) > 0.02 && spread(before, &after) < 0.02);
    }
}

// Bug: closed snow kept the whole normal map of the rock under it, and under an overcast sky it had no shape of its own.
JAGE_TEST(snow, closed_snow_under_cloud_hides_the_rocks_relief_and_shows_its_own) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    g.images["bump"] = texture(16, false, &bump);
    rn::MaterialAsset rock = Ground::lit();
    rock.textures["_BumpMap"] = "bump";
    rock.surface.base_map_st = {32, 32, 0, 0};  // a bump of 0.5 m
    const std::uint32_t rough = g.surface(rock), smooth = g.surface(Ground::lit());
    g.light(0, 1);
    g.look(0, 0, 2);
    const auto shot = [&](std::uint32_t material, float amount) { g.use(material); g.snow(amount); return g.shot(256); };
    const std::vector<float> bare = shot(rough, 0), snowed = shot(rough, 1), level = shot(smooth, 0), own = shot(smooth, 1);
    std::printf("    relief under cloud: the rock %.4f, left in its snow %.4f, the level ground %.5f, the snow's own %.4f\n", spread(bare), spread(snowed, &own), spread(level), spread(own));
    JAGE_CHECK(spread(bare) > 0.01 && spread(snowed, &own) < 0.4 * spread(bare));
    JAGE_CHECK(spread(level) < 0.002 && spread(own) > 0.01);
}

// A game with snow packs its opaque surfaces with it beside the bare form, a refusing one too; a game without packs none of it. In content that
// is not known the snow it names counts and a Wetness it does not name brings nothing.
JAGE_TEST(snow, the_census_asks_the_snow_forms_beside_the_bare_ones_of_a_game_with_snow_only) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    rn::MaterialAsset refusing = Ground::lit();
    refusing.lying_snow = false;
    (void)g.surface(refusing);
    rn::RenderSettings s;
    s.width = s.height = 32;
    const std::array<std::size_t, 4> without = lit_forms(*g.renderer, s, game_with({})), with = lit_forms(*g.renderer, s, game_with({kSnowy})), unknown = lit_forms(*g.renderer, s, game_with({kSnowy}, false));
    std::printf("    Lit forms: %zu bare and %zu with the lying snow in a game without it, %zu and %zu with it, %zu and %zu where the rest is not known\n", without[0], without[1], with[0], with[1], unknown[0], unknown[1]);
    JAGE_CHECK(without[0] > 0 && without[1] == 0 && with[0] == without[0] && with[1] > 0);
    JAGE_CHECK(unknown[0] >= without[0] && unknown[1] >= with[1] && without[2] + with[2] + unknown[2] + without[3] + with[3] + unknown[3] == 0);
}

// Bug: content with snow packed its surfaces in that form alone, and no pipeline of it that reads the resolved sun shadow.
JAGE_TEST(snow, a_packed_game_makes_no_pipeline_of_a_surface_when_snow_and_rain_come_and_go) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the lying snow")) return;
    const std::array<std::uint32_t, 3> kinds = g.kinds();
    g.world.get<rn::Light>(g.sun)->shadows = true;
    g.look(0, 0, 30);
    rn::RenderSettings s = Ground::settings(64, true);
    s.depth_normals_prepass = true;
    s.sun_visibility = true;  // off by default
    JAGE_CHECK(g.renderer->census(s, game_with({kSnowy, kRainy})) > 0);
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::size_t made = 0, drawn = 0, read_the_sun = 0;
    for (const std::uint32_t kind : kinds) {
        const std::string name = "renderer-" + std::string(g.renderer->materials().shader_of(kind));
        g.use(kind);
        for (int weather = 0; weather < 4; ++weather) {
            g.snow((weather & 1) != 0 ? 0.5f : 0.0f);
            g.wet((weather & 2) != 0 ? 1.0f : 0.0f, 0);
            (void)g.shot(s);
            drawn += g.renderer->buckets().size();
            for (const rn::Bucket& b : g.renderer->buckets()) read_the_sun += rn::has_sun_read(b.variant) ? 1u : 0u;
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "pipeline" || o.name != name) continue;
                ++made;
                std::printf("    built in play, %s%s: %s (%s)\n", (weather & 1) != 0 ? "snow" : "no snow", (weather & 2) != 0 ? " and rain" : "", o.name.c_str(), o.cause.c_str());
            }
        }
    }
    jage::rhi::note_objects(false);
    std::printf("    %zu pipelines built in play, %zu of %zu draws read the resolved sun shadow\n", made, read_the_sun, drawn);
    JAGE_CHECK(made == 0 && drawn == kinds.size() * 4 && read_the_sun == drawn);
}

JAGE_TEST(wetness, solid_ground_shares_its_depth_pipeline_through_rain_snow_and_bounce) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the solid ground")) return;
    const auto& caps = g.dev->capabilities();
    if (jage::rhi::supported_samples(caps, 4) != 4) { std::printf("    the device has no 4-sample targets\n"); return; }
    const bool proven = rn::prepass_depth_proven(caps.backend) && caps.binding != jage::rhi::BindingModel::TextureSlots;
    g.look(0, 0, 30);
    g.world.get<rn::Camera>(g.camera)->msaa = 4;
    rn::RenderSettings s = Ground::settings(32);
    s.msaa = 4;
    s.depth_equal = true;
    s.forward_targets = rn::ForwardTargets::Depth;
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    for (const std::uint32_t surface : {g.surface(Ground::lit()), g.graph(sg::new_graph("ground", sg::TargetMaterial::Lit))}) {
        g.use(surface);
        const std::string name = "renderer-" + std::string(g.renderer->materials().shader_of(surface));
        std::size_t depth = 0, shaded = 0;
        std::uint64_t vertex = 0;
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        enum class Form { Dry, Wet, Snow, Bounce };
        for (const Form form : {Form::Dry, Form::Wet, Form::Snow, Form::Bounce}) {
            g.wet(form == Form::Wet ? 1.0f : 0.0f, 0);
            g.snow(form == Form::Snow ? 0.5f : 0.0f);
            s.gi_bounce = form == Form::Bounce ? rn::GiBounce::Pixel : rn::GiBounce::Off;
            (void)g.shot(s);
            JAGE_CHECK(g.renderer->buckets().size() == 1);
            JAGE_CHECK(g.draws_wet_form() == (form == Form::Wet) && g.draws_snow_form() == (form == Form::Snow));
            for (const rn::Bucket& b : g.renderer->buckets()) JAGE_CHECK(((b.variant & rn::kLitBounce) != 0) == (form == Form::Bounce));
            JAGE_CHECK(g.renderer->stats().solid_depth_draws == (proven ? 1u : 0u));
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "pipeline" || o.name != name) continue;
                if (o.keys.size() == 1) ++depth;
                else if (o.cause.ends_with(" equal") == proven) ++shaded;
                if (o.keys.empty()) continue;
                if (vertex == 0) vertex = o.keys.front();
                JAGE_CHECK(o.keys.front() == vertex);
            }
        }
        jage::rhi::note_objects(false);
        std::printf("    %s: dry, wet, snow and bounce made %zu depth alone and %zu %s pipelines\n", name.c_str(), depth, shaded, proven ? "equal" : "draw order");
        JAGE_CHECK(depth == (proven ? 1u : 0u));
        JAGE_CHECK(vertex != 0 && shaded == 4);
    }
}

// The film darkens every surface alike; the puddles are the same patches on each, and take the share of level ground they are given.
JAGE_TEST(wetness, lit_graph_and_terrain_surfaces_darken_alike_and_carry_the_same_puddles) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the wet surfaces")) return;
    const std::array<std::uint32_t, 3> kinds = g.kinds();
    // the law of a soaked surface: the share of its light a rough one of this colour and smoothness keeps
    const auto soaked = [](double albedo, double smoothness) { const double held = 0.55 * (1 - 0.7 * smoothness); return (1 - held) / (1 - held * albedo); };
    // the graph's grey of 0.5 and the layer's of 51 / 255 are sRGB
    const double left[3] = {soaked(0.2, 0), soaked(0.21404, 0.5), soaked(0.033105, 0)};
    // under cloud alone: the sun's highlight on a film is no even picture
    g.light(0, 1);
    g.look(0, 0, 30);
    std::vector<float> patches[3];
    for (std::size_t k = 0; k < kinds.size(); ++k) {
        g.use(kinds[k]);
        g.wet(0, 0);
        const std::vector<float> dry = g.shot(256);
        JAGE_CHECK(!g.draws_wet_form());
        g.wet(1, 0);
        const std::vector<float> film = g.shot(256);
        JAGE_CHECK(g.draws_wet_form());
        g.renderer->set_wet_surfaces_packed(false);
        const std::vector<float> left_out = g.shot(256);
        JAGE_CHECK(!g.draws_wet_form() && spread(dry, &left_out) < 1e-6);
        g.renderer->set_wet_surfaces_packed(true);
        g.wet(0, 1);
        const std::vector<float> flooded = g.shot(256);
        g.wet(0, 0.35f);
        patches[k] = covers(dry, g.shot(256), flooded);
        std::size_t other = 0;
        for (std::size_t i = 0; i < patches[k].size(); ++i) other += (patches[k][i] > 0.5f) != (patches[0][i] > 0.5f) ? 1u : 0u;
        const double apart = static_cast<double>(other) / static_cast<double>(std::max<std::size_t>(patches[k].size(), 1)), darker = mean(film) / mean(dry);
        std::printf("    surface %zu: the film leaves %.3f of the light (the law %.3f), spread %.4f; 0.35 of puddles cover %.3f, spread %.3f, %.4f of the pixels unlike Lit's\n", k, darker, left[k], spread(film), mean(patches[k]), spread(patches[k]), apart);
        JAGE_CHECK(std::fabs(darker - left[k]) < 0.02 && spread(film) < 0.02);
        JAGE_CHECK(mean(patches[k]) > 0.25 && mean(patches[k]) < 0.45 && spread(patches[k]) > 0.6 && apart < 0.05);
    }
}

// What a material says about the rain, and the map that says where its puddles stand; a cover keeps the ground under it dry.
JAGE_TEST(wetness, a_material_refuses_the_rain_or_the_puddles_and_a_cover_keeps_the_ground_dry) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the wet surfaces")) return;
    g.look(0, 0, 16);
    rn::MaterialAsset none = Ground::lit(), film = Ground::lit();
    none.rain_wetness = rn::RainWetness::None;
    film.rain_wetness = rn::RainWetness::Film;
    const auto wetter = [&](std::uint32_t material, float level, float share) {
        g.use(material);
        g.wet(0, 0);
        const double dry = mean(g.shot(64, true));
        g.wet(level, share);
        return mean(g.shot(64, true)) / dry;
    };
    const std::uint32_t plain = g.surface(Ground::lit());
    const double full = wetter(plain, 1, 1), refused = wetter(g.surface(none), 1, 1), no_puddles = wetter(g.surface(film), 0, 1), wet_film = wetter(g.surface(film), 1, 1);
    std::printf("    left of the light: full %.3f, none %.5f, film without rain on it %.5f, film %.3f\n", full, refused, no_puddles, wet_film);
    JAGE_CHECK(full < 0.75 && std::fabs(refused - 1) < 1e-4 && std::fabs(no_puddles - 1) < 1e-4 && wet_film < 0.75);
    // 1 fills first, 0 never
    g.images["low"] = texture(4, false, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 4>{255, 255, 255, 255}; });
    g.images["high"] = texture(4, false, [](std::uint32_t, std::uint32_t) { return std::array<std::uint8_t, 4>{0, 0, 0, 255}; });
    rn::MaterialAsset low = Ground::lit(), high = Ground::lit();
    low.textures["_PuddleMap"] = "low";
    high.textures["_PuddleMap"] = "high";
    const double filled = wetter(g.surface(low), 0, 0.1f), spared = wetter(g.surface(high), 0, 0.9f);
    std::printf("    a puddle map of ones leaves %.3f of the light at a share of 0.1, one of zeros %.5f at 0.9\n", filled, spared);
    JAGE_CHECK(filled < 0.75 && std::fabs(spared - 1) < 1e-4);
    // under a cover of 8 m, 5 m up
    g.use(plain);
    g.wet(0, 0);
    const std::vector<float> dry = g.shot(64, true);
    g.wet(1, 0);
    const std::vector<float> soaked = g.shot(64, true);
    (void)g.cover({0, 5, 0}, {8, 0.4f, 8}, rn::WeatherCover::Only);
    g.above(64);
    const std::vector<float> c = covers(dry, g.shot(64, true), soaked);
    double sum[2] = {0, 0}, n[2] = {0, 0};
    for (std::size_t y = 0; y < 64; ++y) for (std::size_t x = 0; x < 64; ++x) {
        const double far = std::max(std::fabs(static_cast<double>(x) - 31.5), std::fabs(static_cast<double>(y) - 31.5)) * 0.5;
        if (far > 3 && far < 6) continue;
        sum[far < 6 ? 0 : 1] += static_cast<double>(c[y * 64 + x]);
        n[far < 6 ? 0 : 1] += 1;
    }
    std::printf("    the film under the cover %.4f, beside it %.4f\n", sum[0] / n[0], sum[1] / n[1]);
    JAGE_CHECK(std::fabs(sum[0] / n[0]) < 0.01 && sum[1] / n[1] > 0.99);
}

// A game with a Wetness asks the wet forms beside the dry ones, with snow too, for a material that refuses the rain as well.
JAGE_TEST(wetness, the_census_asks_the_wet_forms_beside_the_dry_ones_of_a_game_with_wetness_only) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the wet surfaces")) return;
    rn::RenderSettings s;
    s.width = s.height = 32;
    rn::MaterialAsset refusing = Ground::lit();
    refusing.rain_wetness = rn::RainWetness::None;
    (void)g.surface(refusing);
    const std::array<std::size_t, 4> without = lit_forms(*g.renderer, s, game_with({})), with = lit_forms(*g.renderer, s, game_with({kRainy})), snowed = lit_forms(*g.renderer, s, game_with({kRainy, kSnowy}));
    std::printf("    Lit forms: %zu dry and %zu wet in a game without a Wetness, %zu and %zu with one; with snow too %zu bare, %zu under snow, %zu wet, %zu both\n", without[0], without[2], with[0], with[2], snowed[0],
                snowed[1], snowed[2], snowed[3]);
    JAGE_CHECK(without[0] > 0 && without[2] == 0 && with[0] == without[0] && with[2] == with[0]);
    JAGE_CHECK(snowed[0] == without[0] && snowed[1] == with[2] && snowed[2] == with[2] && snowed[3] == with[2]);
}

// The forms are named from the keys the list is made from, before a stage is compiled: never more of them than pipelines listed.
JAGE_TEST(wetness, a_census_names_its_forms_and_above_its_ceiling_compiles_none_of_them) {
    std::size_t named[2] = {0, 0}, listed[2] = {0, 0};
    for (const bool rainy : {false, true}) {
        Ground g;
        if (!jage::test::require_graphics_device(g.ok, "the census's forms")) return;
        (void)g.kinds();
        g.world.get<rn::Light>(g.sun)->shadows = true;
        const rn::RenderSettings s = Ground::settings(64, true);
        rn::ShaderCensus c = rainy ? game_with({kRainy}) : game_with({});
        c.list_only = true;
        c.ceiling = 1;
        const jage::test::TempDir folder("census-ceiling");
        const std::string log = folder.child("requests.txt");
        jage::rhi::record_pipelines(true);
        JAGE_CHECK(jage::platform::write_text(log, ""));
        jage::shaders::set_request_log(log);
        JAGE_CHECK(g.renderer->census(s, c) == 0 && g.renderer->census_over_ceiling());
        jage::shaders::set_request_log("");
        std::string asked;
        JAGE_CHECK(jage::platform::read_text(log, asked));
        named[rainy ? 1 : 0] = g.renderer->census_forms().size();
        JAGE_CHECK(asked.find("fsLit<") == std::string::npos && jage::rhi::pipeline_list_size(jage::rhi::described_pipelines()) == 0);
        std::size_t wet = 0;
        for (const rn::Renderer::CensusForm& f : g.renderer->census_forms()) {
            JAGE_CHECK(!f.shader.empty() && !f.pass.empty() && !f.detail.empty());
            wet += f.reason.starts_with("wet") ? 1u : 0u;
        }
        JAGE_CHECK((wet > 0) == rainy);
        c.ceiling = 0;
        JAGE_CHECK(g.renderer->census(s, c) > 0 && !g.renderer->census_over_ceiling());
        const std::vector<std::string> unlisted = g.renderer->census_unlisted_groups();
        listed[rainy ? 1 : 0] = jage::rhi::pipeline_list_size(jage::rhi::merge_pipeline_lists(jage::rhi::recorded_pipelines_without(unlisted), jage::rhi::described_pipelines_without(unlisted)));
        jage::rhi::record_pipelines(false);
        std::printf("    %s: %zu forms named, %zu of them wet, %zu pipelines listed\n", rainy ? "with rain" : "without rain", g.renderer->census_forms().size(), wet, listed[rainy ? 1 : 0]);
        JAGE_CHECK(g.renderer->census_forms().size() == named[rainy ? 1 : 0] && named[rainy ? 1 : 0] <= listed[rainy ? 1 : 0]);
    }
    JAGE_CHECK(named[1] > named[0] && listed[1] - listed[0] == named[1] - named[0]);
}

// A cover over the ground, unseen itself: the ground under it stays bare, the ground beside it is as white as without it.
JAGE_TEST(overhead, a_cover_keeps_the_snow_off_the_ground_under_it) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the map from above")) return;
    g.look(0, 0, 16);
    g.use(g.surface(Ground::lit()));
    g.snow(0);
    const std::vector<float> bare = g.shot(64, true);
    g.snow(1);
    const std::vector<float> closed = g.shot(64, true);
    const jage::ecs::Entity block = g.cover({0, 5, 0}, {8, 0.4f, 8}, rn::WeatherCover::Only);
    g.above(64);
    const auto shares = [&](double& under, double& beside) {
        const std::vector<float> c = covers(bare, g.shot(64, true), closed);
        double sum[2] = {0, 0}, n[2] = {0, 0};
        // half a metre a pixel: 3 m from the middle lie under the cover, 6 m beside it
        for (std::size_t y = 0; y < 64; ++y) for (std::size_t x = 0; x < 64; ++x) {
            const double far = std::max(std::fabs(static_cast<double>(x) - 31.5), std::fabs(static_cast<double>(y) - 31.5)) * 0.5;
            if (far > 3 && far < 6) continue;
            sum[far < 6 ? 0 : 1] += static_cast<double>(c[y * 64 + x]);
            n[far < 6 ? 0 : 1] += 1;
        }
        under = sum[0] / n[0]; beside = sum[1] / n[1];
    };
    double under = 1, beside = 0, open = 0, rest = 0;
    shares(under, beside);
    g.renderer->request_overhead({});
    shares(open, rest);
    std::printf("    snow under the cover %.4f, beside it %.4f; without the map %.4f and %.4f\n", under, beside, open, rest);
    JAGE_CHECK(std::fabs(under) < 0.01 && beside > 0.99 && open > 0.99 && rest > 0.99);
    // a cover that covers nothing, and one that goes
    g.above(64);
    g.world.get<rn::MeshRenderer>(block)->weather_cover = rn::WeatherCover::Off;
    g.world.get<rn::MeshRenderer>(block)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    for (int i = 0; i < 4; ++i) (void)g.shot(64, true);
    shares(under, beside);
    JAGE_CHECK(under > 0.99 && beside > 0.99);
    g.world.get<rn::MeshRenderer>(block)->weather_cover = rn::WeatherCover::Auto;
    for (int i = 0; i < 4; ++i) (void)g.shot(64, true);
    shares(under, beside);
    JAGE_CHECK(std::fabs(under) < 0.01 && beside > 0.99);
    g.world.destroy(block);
    for (int i = 0; i < 4; ++i) (void)g.shot(64, true);
    shares(under, beside);
    JAGE_CHECK(under > 0.99 && beside > 0.99);
}

// A slope of 40 degrees rises 0.8 m over the texels one point reads in the coarse map: more than the bias, and no cover of itself.
JAGE_TEST(overhead, a_slope_is_no_cover_of_itself) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the map from above")) return;
    g.look(0, 0, 16);
    g.use(g.surface(Ground::lit()));
    g.stand({0, 0, 0}, 40);
    g.snow(1, -60);
    const std::vector<float> without = g.shot(64, true);
    g.above(128);
    const std::vector<float> with = g.shot(64, true);
    JAGE_CHECK(g.renderer->overhead_map().valid);
    const double apart = spread(without, &with);
    std::printf("    the slope's snow with the map differs from the one without it by %.5f\n", apart);
    JAGE_CHECK(apart < 1e-3);
}

// The map costs a frame only when a cover changed or the camera left its place; its depths reach the CPU with the place they belong to.
JAGE_TEST(overhead, the_map_is_drawn_again_only_for_a_change_or_a_new_place) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the map from above")) return;
    g.use(g.surface(Ground::lit()));
    g.look(100, 0, 16);
    g.stand({100, 0, 0});
    const jage::ecs::Entity block = g.cover({100, 5, 0}, {8, 0.4f, 8}, rn::WeatherCover::Only);
    g.above(64, true);
    const rn::OverheadMap& m = g.renderer->overhead_map();
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) (void)g.shot(16, true); };
    frames(1);
    JAGE_CHECK(m.valid && m.drawn && m.draws == 1 && m.places == 1);
    frames(12);
    JAGE_CHECK(!m.drawn && m.draws == 1 && m.places == 1);
    // world points under the cover's middle, over it and beside it; its top stands at 5.2 m
    const rn::OverheadDepths& d = g.renderer->overhead_depths();
    const double under[3] = {101, 0, 1}, over[3] = {101, 6, 1}, beside[3] = {110, 0, 0}, off[3] = {300, 0, 0};
    std::printf("    read %llu times: %.3f m under the cover, %.3f m over it\n", static_cast<unsigned long long>(d.reads), static_cast<double>(d.cover_above(under)), static_cast<double>(d.cover_above(over)));
    JAGE_CHECK(d.reads == 1 && std::fabs(d.cover_above(under) - 5.2f) < 0.05f && std::fabs(d.cover_above(over) + 0.8f) < 0.05f);
    JAGE_CHECK(std::isinf(d.cover_above(off)) && std::fabs(d.cover_above(beside)) < 0.05f);
    // the cover moves: one more map, not one a frame
    g.world.get<jage::scene::Transform>(block)->position = {110, 5, 0};
    frames(12);
    JAGE_CHECK(m.draws == 2 && m.places == 1 && d.reads == 2 && std::fabs(d.cover_above(beside) - 5.2f) < 0.05f);
    // a step within the map's room draws none, one beyond it a map at a new place in the same frame
    g.look(104, 0, 16);
    frames(6);
    JAGE_CHECK(m.draws == 2 && m.places == 1);
    g.look(120, 0, 16);
    frames(1);
    JAGE_CHECK(m.drawn && m.draws == 3 && m.places == 2 && std::fabs(m.centre[0] - 120) < 0.26 && std::fabs(m.centre[2]) < 0.26);
    g.renderer->request_overhead({});
    frames(1);
    JAGE_CHECK(!m.valid && !m.texture.valid() && d.depth.empty() && m.draws == 3);
}

// Without a light that casts a shadow the map draws into its own texture alone: no frame clears the lights' atlas for it.
JAGE_TEST(overhead, the_map_alone_leaves_the_lights_shadow_atlas_as_it_is) {
    Ground g;
    if (!jage::test::require_graphics_device(g.ok, "the map from above")) return;
    g.use(g.surface(Ground::lit()));
    g.look(100, 0, 16);
    g.stand({100, 0, 0});
    (void)g.cover({100, 5, 0}, {8, 0.4f, 8}, rn::WeatherCover::Only);
    g.above(64);
    const rn::RenderSettings s = Ground::settings(16, true);
    jage::rhi::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "overhead-test-target";
    const jage::rhi::TextureHandle target = g.dev->create_texture(td);
    std::size_t maps = 0, atlases = 0;
    // the map looks for changed covers every fourth frame
    for (int i = 0; i < 9; ++i) {
        g.world.advance_tick();
        jage::rendergraph::Graph graph(*g.dev);
        g.dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "overhead-test-target");
        g.renderer->render(g.world, graph, id, s);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        const bool compiled = graph.compile();
        JAGE_CHECK(compiled);
        if (compiled) {
            graph.execute();
            for (const jage::rendergraph::PassStats& p : graph.frame_data().passes) {
                if (p.culled) continue;
                maps += p.name == "overhead-map" ? 1 : 0;
                atlases += p.name == "shadows" ? 1 : 0;
            }
        }
        g.dev->end_frame();
        g.dev->wait_idle();
        graph.release();
    }
    g.dev->destroy(target);
    std::printf("    9 frames: the map drawn %zu times, the lights' atlas %zu times\n", maps, atlases);
    JAGE_CHECK(maps == 1 && atlases == 0);
}
