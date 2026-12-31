// Every draw mode of the Scene view over one scene with one of each kind of thing it draws (manual 14, "Scene view draw modes").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "render_scene.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/terrain/render.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/vegetation/render.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace rn = jage::renderer;
namespace sd = jage::vegetation::scene_detail;
namespace sg = jage::shadergraph;
namespace tr = jage::terrain;
namespace vg = jage::vegetation;
namespace wa = jage::water;

namespace {
constexpr std::uint32_t kW = 160, kH = 90;
constexpr std::uint64_t kIds = 0x6b696e6400ull;
using Pixels = std::vector<float>;

float flat(std::int64_t, std::int64_t, const void*) { return 0.0f; }

const float* at(const Pixels& px, std::size_t i) { return &px[i * 4]; }
bool differs(const float* x, const float* y, float by = 0.01f) { return std::fabs(x[0] - y[0]) > by || std::fabs(x[1] - y[1]) > by || std::fabs(x[2] - y[2]) > by; }
// Whether two colours can be told apart on a screen: eight steps of 255 in a channel, so a dark line counts over dark water too.
bool seen_apart(const float* x, const float* y) {
    const auto shown = [](float linear) { return std::pow(std::clamp(linear, 0.0f, 1.0f), 1.0f / 2.2f); };
    return std::fabs(shown(x[0]) - shown(y[0])) > 0.031f || std::fabs(shown(x[1]) - shown(y[1])) > 0.031f || std::fabs(shown(x[2]) - shown(y[2])) > 0.031f;
}

// The ground's surface graph: every channel of the painted layers handed on, so the picture is the engine's own ground's.
std::string write_ground_graph(const std::string& dir, std::string& error) {
    sg::Graph g = sg::new_graph("kinds-ground", sg::TargetMaterial::Lit);
    std::string surface;
    if (!sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), surface, error)) return {};
    for (const std::string& b : g.fragment_blocks) {
        const std::string channel = g.find_node(b)->setting("descriptor");
        const int from = channel == "SurfaceDescription.BaseColor" ? 0 : channel == "SurfaceDescription.NormalTS" ? 2 : channel == "SurfaceDescription.Smoothness" ? 5 : channel == "SurfaceDescription.Metallic" ? 6 : -1;
        if (from >= 0 && !sg::connect(g, surface, from, b, 0, error)) return {};
    }
    const j::Value material(j::Object{{"shader", j::Value("ShaderGraph")}, {"graph", j::Value("ground.shadergraph.json")}, {"properties", j::Value(j::Object{})}});
    if (!p::write_text(p::join(dir, "ground.shadergraph.json"), g.write()) || !p::write_text(p::join(dir, "ground.material.json"), j::write(material))) { error = "the ground's graph was not written"; return {}; }
    return "ground.material.json";
}

// One thing of a kind: the picture's pixels it alone covers in the shaded view.
struct Kind {
    std::string name;
    jage::ecs::Entity entity{};  // invalid: the ground or the plants
    bool prepass = true;         // the depth-normals prepass draws it
    std::vector<bool> mask;
    std::size_t pixels = 0;
};

// The ground and the plants on it are one view, the other kinds stand before the empty sky in a second one.
struct KindScene {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    jage::test::TempDir assets{"draw-mode-kinds", true};
    sd::Meadow m;
    std::vector<Kind> kinds;  // the first two the ground and the plants
    rn::RenderSettings settings;
    std::string error;
    bool ok = false;

    KindScene() { ok = build() && measure(); }
    ~KindScene() { if (renderer != nullptr) wa::detach_renderer(*renderer); }
    KindScene(const KindScene&) = delete;
    KindScene& operator=(const KindScene&) = delete;

    void meadow_view(float aside = 0) { sd::aim(m.stage, {64 + aside, 0.25f, 100}, {64 + aside, 0.4f, 60}); }
    void objects_view(float aside = 0) { sd::aim(m.stage, {64 + aside, 2, 130}, {64 + aside, 1.2f, 140}); }
    // two frames: a surface's runtime material is made in the first
    bool draw(const rn::RenderSettings& s, Pixels& out) {
        for (int f = 0; f < 2; ++f) {
            m.stage.world.advance_tick();
            if (!renderer->render_to_float(m.stage.world, s, out, error)) { std::printf("    render: %s\n", error.c_str()); return false; }
        }
        return out.size() == std::size_t{kW} * kH * 4;
    }

private:
    jage::ecs::Entity stand(std::uint32_t mesh, std::uint32_t material, float x, std::uint64_t id) {
        jage::ecs::World& w = m.stage.world;
        const jage::ecs::Entity e = w.create<jage::scene::Transform, rn::MeshRenderer>();
        w.get<jage::scene::Transform>(e)->position = {x, 3, 140};
        w.get<jage::scene::Transform>(e)->rotation = {0, 0.2588190f, 0, 0.9659258f};
        renderer->bind_mesh(id, mesh);
        renderer->bind_material(id + 1, material);
        w.get<rn::MeshRenderer>(e)->mesh.id = id;
        w.get<rn::MeshRenderer>(e)->material.id = id + 1;
        return e;
    }

    bool build_meadow() {
        sd::MeadowOptions o;
        o.lit = true;
        vg::Table table;
        {
            sd::Meadow hills;  // its table of two classes on level ground here
            if (!sd::build_meadow(*renderer, o, hills, error)) return false;
            table = hills.table;
        }
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 129; wt.quantum = 1.0 / 1024.0; wt.layers = {"grass"};
        jage::scene::WorldGrid wg;
        wg.cell = 128.0; wg.count_x = wg.count_z = 1;
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer grass;
        grass.albedo.width = grass.albedo.height = 32;
        for (int i = 0; i < 32 * 32; ++i) grass.albedo.pixels.insert(grass.albedo.pixels.end(), {90, 160, 60, 255});
        tm.layers.push_back(std::move(grass));
        tm.surface_material = write_ground_graph(assets.path(), error);
        tm.assets_dir = assets.path();
        if (tm.surface_material.empty() || !m.tiles.open_function(wt, wg, &flat, nullptr, error)) return false;
        m.terrain = tr::TerrainRenderer::create(*renderer, wt, wg, 1, tm, error);
        tr::RenderTile tile;
        if (m.terrain == nullptr || !m.tiles.bake(0, 0, tile, error) || !m.terrain->add(std::move(tile), error)) return false;
        m.cells = vg::VegetationRenderer::create(*renderer, *m.terrain, wg, std::move(table), sd::meadow_sources(*renderer, o), error);
        if (m.cells == nullptr || !m.cells->admit(0, 0, vg::deflate_cells(sd::meadow_cells(o, 128)), error)) return false;
        sd::stage_view(m.stage, 50, 400);
        // white light from everywhere, so what the lighting view tints is a surface's own
        m.stage.world.get<rn::Light>(m.stage.sun)->color = {1, 1, 1, 1};
        const jage::ecs::Entity sky = m.stage.world.create<jage::scene::Transform, rn::Environment>();
        m.stage.world.get<rn::Environment>(sky)->ambient_mode = rn::AmbientMode::Flat;
        m.stage.world.get<rn::Environment>(sky)->reflection_intensity = 0;  // without a skybox a surface reflects the camera's magenta clear colour
        m.stage.world.get<rn::Environment>(sky)->ambient_sky_color = {0.2f, 0.2f, 0.2f, 1};
        kinds.push_back({"the ground with its surface graph", {}, true, {}, 0});
        kinds.push_back({"the plants", {}, true, {}, 0});
        return true;
    }

    bool build_objects() {
        jage::ecs::World& w = m.stage.world;
        const a::MeshPrimitive shape = rn::make_cube(1.6f);
        const std::uint32_t cube = renderer->meshes().add_primitive("kinds/cube", shape);
        rn::GpuMaterial red;
        red.sampler = renderer->textures().sampler();
        red.base_color[0] = 0.8f; red.base_color[1] = 0.2f; red.base_color[2] = 0.1f;
        const std::uint32_t lit = renderer->materials().add("kinds/lit", red, "Lit", false, true);
        kinds.push_back({"a Lit material", stand(cube, lit, 58, kIds), true, {}, 0});

        std::vector<std::string> issues;
        sg::Graph graph = sg::new_graph("kinds", sg::TargetMaterial::Lit);
        const j::Value blue(j::Array{j::Value(0.2), j::Value(0.3), j::Value(0.9)});
        for (const std::string& b : graph.fragment_blocks)
            if (graph.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor" && !sg::set_input(graph, b, 0, blue, error)) return false;
        const std::uint32_t graph_material = rn::add_graph_material(renderer->materials(), renderer->textures(), "kinds/graph", graph, "kinds/graph", sg::default_material(graph, "kinds/graph", "kinds/graph"),
                                                                    rn::MaterialTextureLoader{}, sg::GenerateOptions{}, issues);
        if (!issues.empty()) { error = issues.front(); return false; }
        kinds.push_back({"a graph material", stand(cube, graph_material, 61, kIds + 0x10), true, {}, 0});

        // a skinned body of one bone
        const std::uint32_t body = renderer->meshes().add_primitive("kinds/body", shape);
        const jage::ecs::Entity skinned = stand(body, lit, 64, kIds + 0x20);
        w.set(skinned, rn::SkinnedMesh{});
        a::MeshBlob blob;
        a::LodLevel level;
        level.mesh = shape;
        level.mesh.joints.assign(shape.positions.size() * 4, 0);
        level.mesh.weights.assign(shape.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < shape.positions.size(); ++v) level.mesh.weights[v * 4] = 1.0f;
        blob.lods.push_back(std::move(level));
        const a::Mat4 inverse_bind[1] = {};
        if (!renderer->bind_skin(kIds + 0x20, blob, inverse_bind)) { error = "the skin was not bound"; return false; }
        renderer->set_pose_source([](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { for (rn::Mat4& b : bones) b = rn::Mat4::translation(0, 0, 0); return !bones.empty(); });
        kinds.push_back({"a skinned body", skinned, true, {}, 0});

        // the far stages: a cell's proxy and an impostor
        rn::GpuMaterial proxy;
        proxy.smoothness = 0.5f;
        kinds.push_back({"a far-field proxy", stand(cube, renderer->materials().add("jage/hlod-proxy", proxy, rn::kHlodShader, false, false), 67, kIds + 0x30), true, {}, 0});
        a::ImpostorBlob atlas;
        atlas.settings.frames = 2;
        atlas.settings.frame_size = 16;
        atlas.frame_width = atlas.frame_height = 16;
        atlas.atlas_size = atlas.atlas_width = atlas.atlas_height = 32;
        atlas.radius = 1;
        atlas.covered_texels = 32 * 32;
        for (int i = 0; i < 32 * 32; ++i) {
            const std::uint8_t albedo[4] = {200, 100, 50, 255}, normal[4] = {255, 128, 128, 255}, surface[4] = {0, 128, 0, 255};
            atlas.albedo.insert(atlas.albedo.end(), albedo, albedo + 4);
            atlas.normal.insert(atlas.normal.end(), normal, normal + 4);
            atlas.depth.push_back(128);
            if (i < 16 * 16) atlas.surface.insert(atlas.surface.end(), surface, surface + 4);  // half the size
        }
        a::ImpostorTextures textures;
        if (!a::encode_impostor_textures(atlas, jage::shaders::default_profile(), textures, error)) return false;
        const std::uint32_t far = renderer->add_impostor("kinds/impostor", atlas, textures);
        if (far == 0xFFFFFFFFu) { error = "the impostor did not upload"; return false; }
        const jage::ecs::Entity tree = stand(cube, lit, 70, kIds + 0x40);
        rn::Impostor component;
        component.screen_fraction = 4;  // at any distance
        w.set(tree, component);
        renderer->bind_impostor(rn::impostor_key(kIds + 0x40, kIds + 0x41, component), far);
        kinds.push_back({"an impostor", tree, false, {}, 0});

        wa::attach_renderer(*renderer);
        const jage::ecs::Entity lake = w.create<jage::scene::Transform, wa::Water>();
        w.get<jage::scene::Transform>(lake)->position = {64, -1, 138};
        w.get<wa::Water>(lake)->size = {5, 2, 5};
        kinds.push_back({"water", lake, false, {}, 0});
        return true;
    }

    bool build() {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        wa::link_water_components();
        device = jage::test::try_create_native_device("draw-mode-kinds", true);
        if (!jage::test::require_graphics_device(device, "the draw modes")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        settings.width = kW; settings.height = kH;
        settings.msaa = 1;
        settings.post = false;
        settings.scene_clipmap = rn::SceneClipmapTier::Off;
        settings.depth_normals_prepass = true;
        settings.time_seconds = 1;
        const bool built = renderer->init(error) && build_meadow() && build_objects();
        if (!built) std::printf("    scene: %s\n", error.c_str());
        JAGE_CHECK(built);
        return built;
    }

    // Each kind's pixels: where the shaded picture with it alone differs from the empty one.
    bool measure() {
        jage::ecs::World& w = m.stage.world;
        Pixels empty, with;
        for (const Kind& k : kinds) if (k.entity.valid()) w.set_enabled(k.entity, false);
        m.cells->set_drawn(false);
        objects_view();
        if (!draw(settings, empty)) return false;
        const float sky[4] = {empty[0], empty[1], empty[2], empty[3]};
        const auto take = [&](Kind& k, const std::function<bool(std::size_t)>& covers) {
            k.mask.assign(std::size_t{kW} * kH, false);
            for (std::size_t i = 0; i < k.mask.size(); ++i) if (covers(i)) { k.mask[i] = true; ++k.pixels; }
            std::printf("    %s: %zu pixels\n", k.name.c_str(), k.pixels);
            JAGE_CHECK(k.pixels >= 60);
        };
        meadow_view();
        Pixels ground;
        if (!draw(settings, ground)) return false;
        take(kinds[0], [&](std::size_t i) { return differs(at(ground, i), sky); });
        m.cells->set_drawn(true);
        for (int f = 0; f < 32 && (f == 0 || m.cells->stats().waiting_blocks != 0); ++f) if (!draw(settings, with)) return false;
        take(kinds[1], [&](std::size_t i) { return !kinds[0].mask[i] && differs(at(with, i), sky); });
        m.cells->set_drawn(false);
        objects_view();
        for (Kind& k : kinds) {
            if (!k.entity.valid()) continue;
            w.set_enabled(k.entity, true);
            if (!draw(settings, with)) return false;
            take(k, [&](std::size_t i) { return differs(at(with, i), sky); });
            w.set_enabled(k.entity, false);
        }
        for (const Kind& k : kinds) if (k.entity.valid()) w.set_enabled(k.entity, true);
        return true;
    }
};

// What a mode shows of a surface.
enum class Shows : std::uint8_t { Normals, Colour, Neutral, Grey, Surface, Motion, Lines, LinesOver, Heat };
struct ModeShows { std::string_view id; Shows shows; };
constexpr ModeShows kModes[] = {{"shaded", Shows::Surface}, {"wireframe", Shows::Lines}, {"shaded-wireframe", Shows::LinesOver}, {"unlit", Shows::Colour}, {"lighting", Shows::Neutral},
                                {"overdraw", Shows::Heat}, {"normals", Shows::Normals}, {"roughness", Shows::Grey}, {"metallic", Shows::Grey}, {"ao", Shows::Grey}, {"motion", Shows::Motion},
                                {"lod", Shows::Colour}, {"mip", Shows::Colour}, {"texel-density", Shows::Colour}, {"shadow-cascades", Shows::Surface}, {"cells", Shows::Surface}};

struct Views { Pixels ground, meadow, objects; };
const Pixels& picture_of(const Views& v, std::size_t kind) { return kind == 0 ? v.ground : kind == 1 ? v.meadow : v.objects; }

bool draw_views(KindScene& k, const rn::RenderSettings& s, bool moving, Views& v) {
    // a moving view: the camera half a metre aside in the frame before
    const auto one = [&](void (KindScene::*view)(float), Pixels& out) {
        if (moving) { (k.*view)(0.5f); if (!k.draw(s, out)) return false; }
        (k.*view)(0);
        if (!moving) return k.draw(s, out);
        k.m.stage.world.advance_tick();
        return k.renderer->render_to_float(k.m.stage.world, s, out, k.error) && out.size() == std::size_t{kW} * kH * 4;
    };
    k.m.cells->set_drawn(false);
    bool ok = one(&KindScene::meadow_view, v.ground);
    k.m.cells->set_drawn(true);
    ok = ok && one(&KindScene::meadow_view, v.meadow);
    k.m.cells->set_drawn(false);
    return ok && one(&KindScene::objects_view, v.objects);
}

// The kind's pixels the picture shows it at as the mode does; `shaded` the lit picture under lines.
bool kind_shown(const Kind& k, Shows shows, const Pixels& px, const float* sky, const Pixels& shaded) {
    std::size_t covered = 0, right = 0;
    for (std::size_t i = 0; i < k.mask.size(); ++i) {
        if (!k.mask[i]) continue;
        const float* c = at(px, i);
        covered += differs(c, sky) ? 1u : 0u;
        const float high = std::max({c[0], c[1], c[2]}), low = std::min({c[0], c[1], c[2]});
        const float x = 2 * c[0] - 1, y = 2 * c[1] - 1, z = 2 * c[2] - 1, length = std::sqrt(x * x + y * y + z * z);
        bool as = true;
        if (shows == Shows::Normals) as = std::fabs(length - 1) < 0.1f;
        else if (shows == Shows::Colour) as = std::fabs(length - 1) > 0.02f;
        else if (shows == Shows::Neutral) as = high > 0.004f && high - low < 0.4f * high;
        else if (shows == Shows::Grey) as = high - low < 0.01f;
        else if (shows == Shows::Lines) as = low > 0.2f;
        else if (shows == Shows::LinesOver) as = seen_apart(c, at(shaded, i));
        right += as ? 1u : 0u;
    }
    const auto pixels = static_cast<double>(k.pixels);
    const bool lines = shows == Shows::Lines || shows == Shows::LinesOver;
    // a far point moves less than a pixel's 0.01
    const bool whole = static_cast<double>(covered) >= pixels * (shows == Shows::Motion ? 0.3 : shows == Shows::Lines ? 0.0 : 0.97);
    const bool shown = whole && (lines ? right >= 12 : static_cast<double>(right) >= pixels * 0.9);
    if (!shown) std::printf("    %s: %zu of %zu pixels covered, %zu as the mode shows them\n", k.name.c_str(), covered, k.pixels, right);
    return shown;
}

KindScene* kind_scene() {
    static KindScene scene;
    return scene.ok ? &scene : nullptr;
}

void shows_every_kind(std::string_view id) {
    KindScene* k = kind_scene();
    if (k == nullptr) return;
    const ed::DrawModeInfo* mode = ed::find_scene_draw_mode(id);
    const auto* expected = std::find_if(std::begin(kModes), std::end(kModes), [&](const ModeShows& m) { return m.id == id; });
    JAGE_CHECK(mode != nullptr && expected != std::end(kModes));
    if (mode == nullptr || expected == std::end(kModes)) return;
    Views shaded, view;
    if (expected->shows == Shows::LinesOver) JAGE_CHECK(draw_views(*k, k->settings, false, shaded));
    rn::RenderSettings s = k->settings;
    s.debug_view = mode->debug_view;
    JAGE_CHECK(draw_views(*k, s, expected->shows == Shows::Motion, view));
    if (view.objects.empty()) return;
    for (std::size_t i = 0; i < k->kinds.size(); ++i)
        JAGE_CHECK(kind_shown(k->kinds[i], expected->shows, picture_of(view, i), view.objects.data(), expected->shows == Shows::LinesOver ? picture_of(shaded, i) : picture_of(view, i)));
    for (const std::string& f : k->renderer->failed_pipelines()) std::printf("    refused: %s\n", f.c_str());
    JAGE_CHECK(k->renderer->failed_pipelines().empty() && k->renderer->stats().view_waiting == 0 && !k->renderer->stats().plain_surfaces);
    // what a surface is does not follow the light on it
    const Shows shows = expected->shows;
    if (shows != Shows::Normals && shows != Shows::Grey && shows != Shows::Colour && id != "shadow-cascades") return;
    const auto sun = [&]() -> float& { return k->m.stage.world.get<rn::Light>(k->m.stage.sun)->intensity; };
    const float bright = std::exchange(sun(), sun() * 0.25f);
    Views dim;
    JAGE_CHECK(draw_views(*k, s, false, dim));
    sun() = bright;
    if (dim.objects.empty()) return;
    for (std::size_t i = 0; i < k->kinds.size(); ++i) {
        std::size_t changed = 0;
        for (std::size_t at_pixel = 0; at_pixel < k->kinds[i].mask.size(); ++at_pixel)
            if (k->kinds[i].mask[at_pixel]) changed += differs(at(picture_of(view, i), at_pixel), at(picture_of(dim, i), at_pixel)) ? 1u : 0u;
        if (changed * 50 > k->kinds[i].pixels) std::printf("    %s: %zu of %zu pixels follow the light\n", k->kinds[i].name.c_str(), changed, k->kinds[i].pixels);
        JAGE_CHECK(changed * 50 <= k->kinds[i].pixels);
    }
}

struct Warnings { std::vector<std::string> lines; };
void keep_warning(const jage::core::Diagnostic& d, void* user) { if (d.severity == jage::core::Severity::Warning) static_cast<Warnings*>(user)->lines.emplace_back(d.message); }
}  // namespace

JAGE_TEST(draw_mode_kinds, the_menu_holds_the_modes_these_tests_draw) {
    std::set<std::string_view> menu, tested;
    for (const ed::DrawModeInfo& m : ed::scene_draw_modes()) menu.insert(m.id);
    for (const ModeShows& m : kModes) tested.insert(m.id);
    JAGE_CHECK(menu == tested);
}
JAGE_TEST(draw_mode_kinds, shaded) { shows_every_kind("shaded"); }
JAGE_TEST(draw_mode_kinds, wireframe) { shows_every_kind("wireframe"); }
JAGE_TEST(draw_mode_kinds, shaded_wireframe) { shows_every_kind("shaded-wireframe"); }
JAGE_TEST(draw_mode_kinds, unlit) { shows_every_kind("unlit"); }
JAGE_TEST(draw_mode_kinds, lighting) { shows_every_kind("lighting"); }
JAGE_TEST(draw_mode_kinds, overdraw) { shows_every_kind("overdraw"); }
JAGE_TEST(draw_mode_kinds, normals) { shows_every_kind("normals"); }
JAGE_TEST(draw_mode_kinds, roughness) { shows_every_kind("roughness"); }
JAGE_TEST(draw_mode_kinds, metallic) { shows_every_kind("metallic"); }
JAGE_TEST(draw_mode_kinds, ambient_occlusion) { shows_every_kind("ao"); }
JAGE_TEST(draw_mode_kinds, motion) { shows_every_kind("motion"); }
JAGE_TEST(draw_mode_kinds, lod_level) { shows_every_kind("lod"); }
JAGE_TEST(draw_mode_kinds, mip_level) { shows_every_kind("mip"); }
JAGE_TEST(draw_mode_kinds, texel_density) { shows_every_kind("texel-density"); }
JAGE_TEST(draw_mode_kinds, shadow_cascades) { shows_every_kind("shadow-cascades"); }
JAGE_TEST(draw_mode_kinds, cells_and_portals) { shows_every_kind("cells"); }

// While a mode's programs are made beside the frames its picture stands: Normals from the prepass at once, the count falls to nothing, and
// neither mode asks for a program a second time.
JAGE_TEST(draw_mode_kinds, a_mode_in_the_making_shows_its_surfaces_and_is_made_once) {
    KindScene k;
    if (!k.ok) return;
    rn::Renderer& r = *k.renderer;
    Views view;
    JAGE_CHECK(draw_views(k, k.settings, false, view));
    r.set_threaded_pipelines(true, 0, 250'000'000);  // a slow driver
    rn::RenderSettings normals = k.settings, wire = k.settings;
    normals.debug_view = ed::find_scene_draw_mode("normals")->debug_view;
    wire.debug_view = rn::kWireframeDebugView;
    // one frame of each view
    const auto frame = [&](const rn::RenderSettings& s, bool plants, bool objects, Pixels& out) {
        k.m.cells->set_drawn(plants);
        if (objects) k.objects_view(); else k.meadow_view();
        k.m.stage.world.advance_tick();
        return r.render_to_float(k.m.stage.world, s, out, k.error);
    };
    // as the Scene view: the picture before it stays until the plain surfaces stand in every form a frame of the mode takes
    const jage::test::HangDeadline wait(120);
    while (!r.debug_view_stands(normals, *k.m.stage.world.get<rn::Camera>(k.m.stage.camera)) && wait.open()) {
        JAGE_CHECK(frame(k.settings, false, true, view.objects));
        p::sleep_ns(1'000'000);
    }
    bool stood = false, began = false;
    while (!stood && wait.open()) {
        std::uint32_t waiting = 0;
        for (const bool objects : {true, false}) {
            JAGE_CHECK(frame(normals, false, objects, objects ? view.objects : view.ground));
            waiting += r.stats().view_waiting;
            stood = stood || (r.stats().plain_surfaces && r.stats().view_waiting != 0);
        }
        if (began && waiting == 0) break;  // the first frame asks and counts nothing yet
        began = began || waiting != 0;
        if (!stood) p::sleep_ns(1'000'000);
    }
    JAGE_CHECK(stood);
    if (stood) JAGE_CHECK(frame(normals, false, true, view.objects));
    if (stood && r.stats().plain_surfaces)
        for (std::size_t i = 0; i < k.kinds.size(); ++i)
            if (i != 1 && k.kinds[i].prepass) JAGE_CHECK(kind_shown(k.kinds[i], Shows::Normals, picture_of(view, i), view.objects.data(), view.objects));
    const auto whole = [&](const rn::RenderSettings& s, Shows shows) {
        std::uint32_t left = 0, frames = 0, rest = 0;
        do {
            left = 0;
            for (int v = 0; v < 3; ++v) {
                JAGE_CHECK(frame(s, v == 1, v == 2, v == 0 ? view.ground : v == 1 ? view.meadow : view.objects));
                left += r.stats().view_waiting;
            }
            // two rounds at rest: the water's views from below, which no picture here shows, are asked ahead and made after the opaques
            rest = left == 0 && r.off_frame_work().unfinished == 0 ? rest + 1 : 0;
            if (rest < 2) p::sleep_ns(1'000'000);
            ++frames;
        } while (rest < 2 && wait.open());
        std::printf("    whole after %u rounds, %llu jobs asked\n", frames, static_cast<unsigned long long>(r.threaded_jobs_asked()));
        JAGE_CHECK(rest == 2);
        for (std::size_t i = 0; i < k.kinds.size(); ++i) JAGE_CHECK(kind_shown(k.kinds[i], shows, picture_of(view, i), view.objects.data(), picture_of(view, i)));
    };
    whole(normals, Shows::Normals);
    whole(wire, Shows::Lines);
    whole(k.settings, Shows::Surface);
    const std::uint64_t jobs = r.threaded_jobs_asked() + jage::rhi::lazy_work().asked;
    whole(normals, Shows::Normals);
    whole(wire, Shows::Lines);
    JAGE_CHECK(r.threaded_jobs_asked() + jage::rhi::lazy_work().asked == jobs);
    r.set_threaded_pipelines(false);
}

// The plain surfaces stand for all of a mode's own programs: with a queue of others before them the worker makes them next.
JAGE_TEST(draw_mode_kinds, the_plain_surfaces_overtake_the_programs_that_wait) {
    KindScene k;
    if (!k.ok) return;
    rn::Renderer& r = *k.renderer;
    rn::RenderSettings normals = k.settings, shaded = k.settings;
    normals.debug_view = ed::find_scene_draw_mode("normals")->debug_view;
    rn::Camera camera = *k.m.stage.world.get<rn::Camera>(k.m.stage.camera);
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    const jage::test::HangDeadline wait(120);
    // how many jobs the worker made until they stand
    const auto stand = [&] {
        std::uint32_t steps = 0;
        while (!r.debug_view_stands(normals, camera) && wait.open()) {
            if (r.step_threaded_pipelines()) ++steps;
            else p::sleep_ns(1'000'000);  // their stages are compiled beside the worker
        }
        return steps;
    };
    (void)stand();
    // every program again at four samples, and nothing of it made
    shaded.msaa = normals.msaa = camera.msaa = k.m.stage.world.get<rn::Camera>(k.m.stage.camera)->msaa = 4;
    r.set_settings_wait(0);
    Pixels out;
    for (int v = 0; v < 3; ++v) {
        k.m.cells->set_drawn(v == 1);
        if (v == 2) k.objects_view(); else k.meadow_view();
        k.m.stage.world.advance_tick();
        JAGE_CHECK(r.render_to_float(k.m.stage.world, shaded, out, k.error));
    }
    const std::uint64_t waiting = r.threaded_jobs_unfinished();
    const std::uint32_t steps = stand();
    std::printf("    %llu jobs wait, the plain surfaces stand after %u\n", static_cast<unsigned long long>(waiting), steps);
    // the job the worker holds, then one for each form of theirs: with the linear depth and without
    JAGE_CHECK(r.debug_view_stands(normals, camera) && waiting > 1 && steps != 0 && steps <= 3);
    r.set_threaded_pipelines(false);
}

// While their own programs are made beside the frames the surfaces stand plain: ground, plants, meshes, skinned bodies and proxies, in every
// frame from the first that is shown, and each ends in its own surface.
JAGE_TEST(draw_mode_kinds, surfaces_in_the_making_stand_plain_until_their_own_are_made) {
    KindScene k;
    if (!k.ok) return;
    rn::Renderer& r = *k.renderer;
    JAGE_CHECK(r.make_stand_in_surfaces());
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);  // no program of a surface's own before each of them stood plain
    rn::RenderSettings s = k.settings;
    s.msaa = k.m.stage.world.get<rn::Camera>(k.m.stage.camera)->msaa = 4;  // no pipeline of theirs was made for it
    r.set_settings_wait(0);  // the frames turn to it at once instead of keeping the former count
    Views view;
    const auto frame = [&](int v) {
        k.m.cells->set_drawn(v == 1);
        if (v == 2) k.objects_view(); else k.meadow_view();
        k.m.stage.world.advance_tick();
        return r.render_to_float(k.m.stage.world, s, v == 0 ? view.ground : v == 1 ? view.meadow : view.objects, k.error);
    };
    const auto stands = [](const Kind& kind) { return kind.name != "an impostor" && kind.name != "water"; };
    const auto covered = [&](std::size_t i) {
        std::size_t n = 0;
        for (std::size_t at_pixel = 0; at_pixel < k.kinds[i].mask.size(); ++at_pixel) n += k.kinds[i].mask[at_pixel] && differs(at(picture_of(view, i), at_pixel), view.objects.data()) ? 1u : 0u;
        return n;
    };
    // without the stand-ins nothing is there while the programs are made
    JAGE_CHECK(frame(2));
    for (std::size_t i = 2; i < k.kinds.size(); ++i) if (stands(k.kinds[i])) JAGE_CHECK(covered(i) == 0);
    r.set_stand_in_surfaces(true);
    std::vector<bool> plain(k.kinds.size(), false);
    std::array<bool, 3> shown{};
    std::uint32_t rounds = 0, held = 0;
    std::uint64_t left = 1;
    bool holds = true;
    const jage::test::HangDeadline wait(120);
    while (left != 0 && wait.open()) {
        left = 0;
        ++rounds;
        for (int v : {2, 0, 1}) {
            JAGE_CHECK(frame(v));
            const rn::RenderStats& st = r.stats();
            left += st.stand_in_draws + st.stand_in_waiting;
            if (st.stand_in_waiting != 0) { ++held; JAGE_CHECK(!shown[static_cast<std::size_t>(v)]); continue; }
            shown[static_cast<std::size_t>(v)] = true;
            for (std::size_t i = v == 2 ? 2 : static_cast<std::size_t>(v); i < (v == 2 ? k.kinds.size() : static_cast<std::size_t>(v) + 1); ++i) {
                if (!stands(k.kinds[i])) continue;
                const std::size_t n = covered(i);
                if (n * 100 < k.kinds[i].pixels * 97) std::printf("    round %u, %s: %zu of %zu pixels\n", rounds, k.kinds[i].name.c_str(), n, k.kinds[i].pixels);
                JAGE_CHECK(n * 100 >= k.kinds[i].pixels * 97);
                if (!plain[i] && st.stand_in_draws != 0) plain[i] = kind_shown(k.kinds[i], Shows::Neutral, picture_of(view, i), view.objects.data(), picture_of(view, i));
            }
        }
        left += r.threaded_jobs_unfinished();
        bool all = true;
        for (std::size_t i = 0; i < k.kinds.size(); ++i) all = all && (plain[i] || !stands(k.kinds[i]));
        if (all && std::exchange(holds, false)) {
            r.set_threaded_pipelines(false);
            r.set_threaded_pipelines(true, 0, 50'000'000);
            left = 1;
        }
        if (left != 0) p::sleep_ns(1'000'000);
    }
    std::printf("    %u rounds, %u frames held\n", rounds, held);
    JAGE_CHECK(left == 0);
    for (std::size_t i = 0; i < k.kinds.size(); ++i) {
        if (!stands(k.kinds[i])) continue;
        if (!plain[i]) std::printf("    %s never stood plain\n", k.kinds[i].name.c_str());
        JAGE_CHECK(plain[i]);
    }
    // the red box, the blue one and the green ground end in their own colours
    const auto colour = [&](std::size_t i) {
        std::array<double, 3> sum{};
        for (std::size_t at_pixel = 0; at_pixel < k.kinds[i].mask.size(); ++at_pixel) if (k.kinds[i].mask[at_pixel]) for (std::size_t c = 0; c < 3; ++c) sum[c] += static_cast<double>(at(picture_of(view, i), at_pixel)[c]);
        return sum;
    };
    const auto ground = colour(0), red = colour(2), blue = colour(3);
    JAGE_CHECK(ground[1] > 1.3 * ground[2] && red[0] > 1.5 * red[2] && blue[2] > 1.5 * blue[0]);
    r.set_stand_in_surfaces(false);
    r.set_threaded_pipelines(false);
}

// A material whose own vertex stage the device refuses in a mode is drawn by its mesh, the ground by the engine's own, and named once.
JAGE_TEST(draw_mode_kinds, a_refused_material_is_drawn_plain_and_named_once) {
    KindScene k;
    if (!k.ok) return;
    k.renderer->refuse_pipelines("view mode wireframe of material");
    Warnings warnings;
    void* previous_user = nullptr;
    const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
    jage::core::set_diagnostic_sink(keep_warning, &warnings);
    Views view;
    rn::RenderSettings s = k.settings;
    s.debug_view = rn::kWireframeDebugView;
    for (int f = 0; f < 2; ++f) JAGE_CHECK(draw_views(k, s, false, view));
    jage::core::set_diagnostic_sink(previous, previous_user);
    std::set<std::string> named;
    std::size_t lines = 0;
    for (const std::string& w : warnings.lines) if (w.find("cannot be drawn in the wireframe view") != std::string::npos) { ++lines; named.insert(w); std::printf("    %s\n", w.c_str()); }
    JAGE_CHECK(lines >= 6 && named.size() == lines && !k.renderer->failed_pipelines().empty());
    if (view.objects.empty()) return;
    for (std::size_t i = 0; i < k.kinds.size(); ++i)
        if (k.kinds[i].name != "the plants" && k.kinds[i].name != "an impostor") JAGE_CHECK(kind_shown(k.kinds[i], Shows::Lines, picture_of(view, i), view.objects.data(), picture_of(view, i)));
}

JAGE_TEST(draw_mode_kinds, the_view_says_which_mode_it_prepares) {
    JAGE_CHECK(ed::mode_preparing_note("wireframe", 12) == "Preparing Wireframe, 12 left");
    JAGE_CHECK(ed::mode_preparing_note("ao", 1) == "Preparing Ambient Occlusion, 1 left");
    JAGE_CHECK(ed::mode_preparing_note("wireframe", 0).empty());
}
