// The terrain's relief near the camera (manual 42, "Relief"): one test per acceptance item.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "../src/relief.hpp"
#include "../src/render_internal.hpp"
#include "slow_producer.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/origin.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/spline/ground_patch.hpp"
#include "jage/spline/render.hpp"
#include "jage/terrain/render.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace tr = jage::terrain;
namespace rn = jage::renderer;
namespace r = jage::rhi;
using jage::schema::Vec3;
using Picture = std::vector<std::uint8_t>;

constexpr std::uint32_t kTexels = 256;
constexpr float kRepeat = 4, kDepth = 0.3f;
// a rut of 1.2 m along z in every 4 m of x: its floor red and low, its walls 6 cm wide, the ground beside it green and high
float ground_height(float x) {
    const float at = std::fabs(x - std::floor(x / kRepeat) * kRepeat - 2.0f);
    return std::clamp((at - 0.6f) / 0.06f, 0.0f, 1.0f);
}
std::vector<tr::TerrainLayer> ruts(float depth, float repeat = kRepeat) {
    std::vector<tr::TerrainLayer> out(1);
    tr::TerrainLayer& l = out[0];
    l.tile_x = l.tile_z = repeat;
    l.smoothness = 0; l.metallic = 0;
    l.depth = depth;
    l.albedo.width = l.albedo.height = l.mask.width = l.mask.height = kTexels;
    l.albedo.srgb = true;
    l.mask.srgb = false;
    l.albedo.pixels.resize(static_cast<std::size_t>(kTexels) * kTexels * 4);
    l.mask.pixels.resize(l.albedo.pixels.size());
    for (std::uint32_t y = 0; y < kTexels; ++y)
        for (std::uint32_t x = 0; x < kTexels; ++x) {
            const float h = ground_height((static_cast<float>(x) + 0.5f) / kTexels * kRepeat);
            const std::size_t p = (static_cast<std::size_t>(y) * kTexels + x) * 4;
            const std::uint8_t colour[4] = {static_cast<std::uint8_t>(h < 0.5f ? 230 : 20), static_cast<std::uint8_t>(h < 0.5f ? 20 : 200), 20, 255};
            const std::uint8_t mask[4] = {0, 255, static_cast<std::uint8_t>(h * 255.0f + 0.5f), 0};
            std::copy_n(colour, 4, &l.albedo.pixels[p]);
            std::copy_n(mask, 4, &l.mask.pixels[p]);
        }
    l.mask_mean = tr::mask_mean(l.mask);
    l.has_mask_mean = true;
    // a flat normal image: the slopes in the pictures are the relief's own
    l.normal.width = l.normal.height = 4;
    l.normal.srgb = false;
    for (int p = 0; p < 16; ++p) l.normal.pixels.insert(l.normal.pixels.end(), {128, 128, 255, 255});
    return out;
}
float level_ground(std::int64_t, std::int64_t, const void*) { return 0.0f; }
// up one metre a metre along x
float hillside(std::int64_t x, std::int64_t, const void*) { return std::clamp(static_cast<float>(x) - 40.0f, 0.0f, 50.0f); }
// a tooth of a metre in every eighth column, which the next level leaves out
float teeth(std::int64_t x, std::int64_t, const void*) { return x % 8 == 1 ? 1.0f : 0.0f; }
float hills(std::int64_t x, std::int64_t z, const void*) { return 4.0f + 1.5f * std::sin(static_cast<float>(x) * 0.21f) * std::cos(static_cast<float>(z) * 0.17f); }

// Two by two chunks of 64 m drawn by one renderer
struct World {
    explicit World(r::Device& dev) : rnd(dev) {}
    [[nodiscard]] bool open(float depth, std::string& error, tr::HeightFn height = &level_ground, const Vec3& sun = {-0.2f, -1, 0}) { return open(ruts(depth), error, height, sun); }
    [[nodiscard]] bool open(std::vector<tr::TerrainLayer> layers, std::string& error, tr::HeightFn height, const Vec3& sun, bool heights_only = false, bool stochastic = false) {
        jage::scene::WorldTerrain t;
        t.set = true; t.samples = 65; t.quantum = 1.0 / 1024.0; t.layers = {"ruts"};
        jage::scene::WorldGrid g;
        g.cell = 64; g.count_x = g.count_z = 2;
        tr::TerrainMaterial m;
        m.layers = std::move(layers);
        m.heights_only = heights_only;
        m.stochastic.enabled = stochastic;
        m.surface_material = surface;
        m.assets_dir = assets;
        m.compression = tr::LayerCompression::None;
        if (!rnd.init(error) || !tiles.open_function(t, g, height, nullptr, error)) return false;
        terrain = tr::TerrainRenderer::create(rnd, t, g, 4, m, error);
        for (std::uint32_t k = 0; terrain != nullptr && k < 4; ++k) {
            tr::RenderTile tile;
            if (!tiles.bake(k % 2, k / 2, tile, error) || !terrain->add(std::move(tile), error)) return false;
        }
        tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 400.0f, sun);
        stage.world.get<rn::Camera>(stage.camera)->near_plane = 0.05f;
        return terrain != nullptr;
    }
    [[nodiscard]] bool draw(const Vec3& eye, const Vec3& target, const rn::RenderSettings& s, Picture& px, std::string& error) {
        tr::detail::aim(stage, eye, target);
        for (int f = 0; f < 2 || ((s.terrain_relief || s.terrain_relief_detail != 0) && !terrain->relief_settled() && f < 600); ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
        return true;
    }
    rn::Renderer rnd;
    tr::WorldTiles tiles;
    std::unique_ptr<tr::TerrainRenderer> terrain;
    tr::detail::Stage stage;
    std::string surface, assets;  // a graph's material and its folder; empty: the terrain's own
};
rn::RenderSettings settings(bool relief, std::uint32_t size = 256) {
    rn::RenderSettings s = tr::detail::check_settings(size, size);
    s.terrain_relief = relief;
    s.terrain_relief_detail = relief ? 8 : 0;
    s.shadow_distance = 40;
    return s;
}
std::size_t differing(const Picture& a, const Picture& b) {
    std::size_t n = a.size() > b.size() ? a.size() - b.size() : b.size() - a.size();
    for (std::size_t p = 0; p < std::min(a.size(), b.size()); ++p) n += a[p] != b[p] ? 1u : 0u;
    return n;
}
bool takes_relief(r::Device& dev) { return tr::detail::relief_capable(dev.capabilities()); }
std::uint32_t count(const Picture& px, bool (*is)(const std::uint8_t*), std::size_t from = 0, std::size_t to = ~std::size_t{0}) {
    std::uint32_t n = 0;
    for (std::size_t p = from * 4; p + 3 < std::min(px.size(), to == ~std::size_t{0} ? px.size() : to * 4); p += 4) n += is(&px[p]) ? 1u : 0u;
    return n;
}
bool red(const std::uint8_t* c) { return c[0] > c[1] + 25 && c[2] < 100; }
// How much less of the floors a picture of `size` rows shows in its lower half when the ruts stand up: each row's ray against the
// exact heights. The view goes along x, `above` metres over a ground that rises by `slope`.
double hidden_floors(const tr::TerrainLayer& l, const Vec3& eye, const Vec3& to, double slope, double above, int size) {
    const double ex = static_cast<double>(eye.x), ax = static_cast<double>(to.x) - ex, ay = static_cast<double>(to.y) - static_cast<double>(eye.y), length = std::hypot(ax, ay), dx = ax / length, dy = ay / length, half = std::tan(0.5235987755982988), side = dx > 0 ? 1 : -1;
    const auto height = [&](double x) { return static_cast<double>(ground_height(static_cast<float>(x) * kRepeat / l.tile_x)); };
    int flat = 0, seen = 0;
    for (int row = size / 2; row < size; ++row) {
        const double y = (1 - (row + 0.5) / (size * 0.5)) * half, rx = dx - y * dy * side, ry = dy + y * dx * side, way = rx / (slope * rx - ry), x = ex + way * above;
        double hit = x;
        for (int k = 0; k <= 4000; ++k) {
            const double up = static_cast<double>(l.depth) * (1 - static_cast<double>(l.mask_mean[2]) - k * 1.001 / 4000);
            hit = x - way * up;
            if ((height(hit) - static_cast<double>(l.mask_mean[2])) * static_cast<double>(l.depth) >= up) break;
        }
        flat += height(x) < 0.5 ? 1 : 0;
        seen += height(hit) < 0.5 ? 1 : 0;
    }
    return 1 - static_cast<double>(seen) / flat;
}
bool cleared(const std::uint8_t* c) { return c[0] > 200 && c[1] < 60 && c[2] > 200; }
}  // namespace

JAGE_TEST(relief, relief_nodes_and_their_fragments_stay_in_the_terrain_rows) {
    auto dev = jage::test::create_native_device("terrain-relief-work");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    if (!w.open(kDepth, error)) { JAGE_CHECK(false); return; }
    Picture image;
    auto s = settings(true);
    s.sun_shadow_cache = false;
    if (!w.draw({52, 1, 60}, {57, 0, 60}, s, image, error)) { JAGE_CHECK(false); return; }
    s.view_work = true;
    s.opaque_overdraw = dev->capabilities().independent_blend;
    JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, image, error));
    JAGE_CHECK(w.terrain->stats().relief_nodes > 0);
    const auto row = w.rnd.take_view_work(1);
    JAGE_CHECK(row.find("passes") && !row.find("error"));
    if (!row.find("passes")) return;
    std::uint64_t nodes = 0;
    for (const auto& pass : row.find("passes")->as_array()) {
        JAGE_CHECK(pass.find("source")->as_string() == "terrain");
        if (pass.find("pass")->as_string().starts_with("forward")) nodes += pass.find("instances")->as_uint();
    }
    JAGE_CHECK(nodes > 0);
    if (!s.opaque_overdraw) return;
    const auto* coverage = row.find("opaque_overdraw");
    JAGE_CHECK(coverage && coverage->find("ready")->as_bool());
    if (!coverage || !coverage->find("ready")->as_bool()) return;
    JAGE_CHECK(coverage->find("terrain")->find("fragments")->as_uint() > 0);
    JAGE_CHECK(coverage->find("other")->find("fragments")->as_uint() == 0);
}

JAGE_TEST(relief, a_ruts_edge_covers_what_lies_behind_it_and_throws_a_shadow) {
    auto dev = jage::test::create_native_device("terrain-relief-edge");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev), low(*dev);
    JAGE_CHECK(w.open(kDepth, error) && low.open(kDepth, error, &level_ground, {-0.7f, -0.7f, 0}));
    JAGE_CHECK(error.empty());
    if (!error.empty()) return;
    // half a metre above the ground across the ruts: a floor past 3 m lies behind its near edge whole
    constexpr std::uint32_t kSize = 256;
    const Vec3 eye{52.0f, kDepth * 0.5f + 0.5f, 60}, far{57.0f, kDepth * 0.5f + 0.02f, 60};
    Picture flat, raised;
    JAGE_CHECK(w.draw(eye, far, settings(false), flat, error) && w.draw(eye, far, settings(true), raised, error));
    // the row the ground 3.5 m away is seen in
    const float pitch = std::atan2(eye.y - far.y, far.x - eye.x), down = std::atan2(eye.y - kDepth * 0.5f, 3.5f) - pitch;
    const auto row = static_cast<std::size_t>((0.5f + 0.5f * std::tan(down) / std::tan(3.14159265f / 6)) * kSize);
    const std::uint32_t before = count(flat, &red, 0, row * kSize), after = count(raised, &red, 0, row * kSize), near_after = count(raised, &red, row * kSize);
    std::printf("    red floor pixels past 3.5 m: %u flat, %u with the relief; nearer with it %u; %u nodes, %u tiles\n", before, after, near_after, w.terrain->stats().relief_nodes, w.terrain->stats().relief_tiles);
    JAGE_CHECK(before > 500u && after * 50 < before && near_after > 200u);
    // from above, the sun at 45 degrees along x: a wall 0.3 m high darkens as much of its floor
    Picture lit, shaded;
    const Vec3 above{66, 6, 60}, below{66.001f, 0, 60};
    JAGE_CHECK(low.draw(above, below, settings(false), lit, error) && low.draw(above, below, settings(true), shaded, error));
    const auto dark = [](const std::uint8_t* c) { return c[0] > c[1] && c[0] < 110; };
    const std::uint32_t floor = count(lit, &red), dark_flat = count(lit, dark), dark_raised = count(shaded, dark);
    std::printf("    %u floor pixels from above, dark ones %u flat and %u with the relief\n", floor, dark_flat, dark_raised);
    JAGE_CHECK(floor > 5000u && dark_flat * 100 < floor && dark_raised * 10 > floor);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(relief, no_crack_at_a_chunks_and_a_steps_border_and_no_swimming_under_a_moving_camera) {
    auto dev = jage::test::create_native_device("terrain-relief-cracks");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    JAGE_CHECK(w.open(kDepth, error, &hills));
    if (!error.empty()) return;
    // around the corner four chunks meet in, close and high, no view as far as the horizon: every pixel shows ground
    std::uint32_t open = 0, views = 0;
    Picture px;
    for (int k = 0; k < 24; ++k) {
        const float turn = static_cast<float>(k) * 0.7f, high = 5.8f + static_cast<float>(k % 6) * 1.6f;
        const Vec3 eye{64.0f + 2.5f * std::sin(turn * 1.7f), high, 64.0f + 2.5f * std::cos(turn * 1.3f)};
        const float reach = 3.0f + static_cast<float>(k % 4) * 1.2f;
        JAGE_CHECK(w.draw(eye, {eye.x + reach * std::sin(turn), 0, eye.z + reach * std::cos(turn)}, settings(true), px, error));
        const std::uint32_t n = count(px, &cleared);
        open += n;
        views += n != 0 ? 1u : 0u;
    }
    std::printf("    24 views around four chunks' corner: %u pixels without ground in %u views\n", open, views);
    JAGE_CHECK(error.empty() && open == 0u);
    // a place's height stays while the camera walks past, and the picture of a pose does not know the way there
    float ground = 0, first[5]{}, most = 0;
    const auto place = [](int k) { return 60.2 + 1.93 * static_cast<double>(k); };
    const rn::RenderSettings s = settings(true);
    for (int step = 0; step <= 20; ++step) {
        const Vec3 eye{62.0f + 0.137f * static_cast<float>(step), 7.4f, 62};
        JAGE_CHECK(w.draw(eye, {eye.x + 3, 4, 66}, s, px, error));
        float h = 0;
        for (int f = 0; f < 60 && (f < 4 || !w.terrain->relief_height(place(0), 63.3, ground, h)); ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        for (int k = 0; k < 5; ++k) {
            JAGE_CHECK(w.terrain->relief_height(place(k), 63.3, ground, h));
            if (step == 0) first[k] = h;
            most = std::max(most, std::fabs(h - first[k]));
        }
    }
    World fresh(*dev);
    Picture again;
    JAGE_CHECK(fresh.open(kDepth, error, &hills));
    const Vec3 end{62.0f + 0.137f * 20.0f, 7.4f, 62};
    JAGE_CHECK(fresh.draw(end, {end.x + 3, 4, 66}, s, again, error));
    std::uint32_t moved = 0;
    for (std::size_t p = 0; p < std::min(px.size(), again.size()); ++p) moved += std::abs(px[p] - again[p]) > 2 ? 1u : 0u;
    std::printf("    five places over 21 steps: %.2f mm at most; the last pose against a fresh start: %u bytes differ\n", static_cast<double>(most) * 1000, moved);
    JAGE_CHECK(most < 0.002f && px.size() == again.size() && moved * 1000 < px.size());
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(relief, a_world_without_depths_keeps_its_picture_and_makes_nothing) {
    auto dev = jage::test::create_native_device("terrain-relief-plain");
    if (!dev) return;
    std::string error;
    World plain(*dev), deep(*dev);
    JAGE_CHECK(plain.open(0, error, &hills) && deep.open(kDepth, error, &hills));
    if (!error.empty()) return;
    const Vec3 eye{60, 7, 60}, to{70, 4, 70};
    Picture on, off, switched;
    JAGE_CHECK(plain.draw(eye, to, settings(false), off, error) && plain.draw(eye, to, settings(true), on, error) && deep.draw(eye, to, settings(false), switched, error));
    const tr::TerrainStats& s = plain.terrain->stats();
    std::printf("    without depths: %u relief nodes, %u tiles, %llu bytes\n", s.relief_nodes, s.relief_tiles, static_cast<unsigned long long>(s.relief_bytes));
    JAGE_CHECK(!on.empty() && on == off && on == switched);
    JAGE_CHECK(s.relief_nodes == 0u && s.relief_tiles == 0u && s.relief_bytes == 0u);
}

rn::GroundPatchDraw white_patch(rn::Renderer& rnd) {
    rn::GpuMaterial m;
    m.sampler = rnd.textures().sampler();
    m.base_map = rnd.textures().add_rgba8("relief-patch-white", 4, 4, std::vector<std::uint8_t>(64, 255), true);
    m.parallax_map = rnd.textures().add_rgba8("relief-patch-white-height", 4, 4, std::vector<std::uint8_t>(64, 128), false);
    rn::GroundPatchDraw d;
    d.material = rnd.materials().add("relief-patch-white", m, "lit.slang", false, false);
    d.depth = 0.06f; d.level = 0.5f; d.edge = 0.2f; d.repeat = 2;
    const std::vector<jage::schema::Vec3d> way{{61, 0, 62}, {68, 0, 62}};
    d.cuts = rn::ground_patch_cuts(way, 3.0f);
    return d;
}

// Bug: the relief's programs read a patch's maps at an index that differs within a draw, and the Vulkan device was made without that feature
JAGE_TEST(relief, its_programs_ask_for_nothing_the_device_was_made_without) {
    auto dev = jage::test::create_native_device("terrain-relief-validated", true);
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    {
        const jage::test::QuietDevices quiet;
        World w(*dev);
        JAGE_CHECK(w.open(kDepth, error, &hills));
        if (!error.empty()) return;
        w.rnd.set_ground_patches({white_patch(w.rnd)});
        Picture px;
        for (const bool raised : {true, false}) {
            rn::RenderSettings s = settings(raised);
            if (!raised) s.terrain_relief_detail = 1;
            JAGE_CHECK(w.draw({60, 7, 60}, {66, 4, 66}, s, px, error));
            std::printf("    %s: %u nodes\n", raised ? "raised" : "flat", w.terrain->stats().relief_nodes);
            JAGE_CHECK(w.terrain->stats().relief_nodes != 0u);
        }
    }
    std::printf("    the layer on %u devices\n", r::validation_count_in_process().devices);
}

// A device that cannot read textures so draws the plain ground and says it once
JAGE_TEST(relief, a_device_without_differing_texture_indices_draws_the_plain_ground) {
    r::DeviceDesc dd;
    dd.name = "terrain-relief-incapable";
    dd.capabilities_off = {"non_uniform_textures"};
    auto dev = jage::test::create_native_device(dd);
    if (!dev || dev->capabilities().binding == r::BindingModel::TextureSlots) return;
    std::string error;
    World w(*dev), never(*dev);
    JAGE_CHECK(w.open(kDepth, error, &hills) && never.open(kDepth, error, &hills));
    if (!error.empty()) return;
    const Vec3 eye{60, 7, 60}, to{66, 4, 66};
    Picture plain, asked;
    rn::RenderSettings off = settings(false), on = settings(true);
    int told = 0;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { if (d.message.find("without its relief") != std::string_view::npos) ++*static_cast<int*>(user); }, &told);
    JAGE_CHECK(w.draw(eye, to, off, asked, error) && never.draw(eye, to, off, plain, error) && differing(plain, asked) == 0 && told == 0);
    w.rnd.set_ground_patches({white_patch(w.rnd)});
    // frame against frame: a fresh world's first frames differ by a step of their own
    std::size_t apart = 0;
    for (int f = 0; f < 6; ++f) {
        JAGE_CHECK(w.rnd.render_to_image(w.stage.world, on, asked, error) && never.rnd.render_to_image(never.stage.world, off, plain, error));
        apart = std::max(apart, differing(plain, asked));
    }
    jage::core::replace_diagnostic_sink(before, before_user);
    std::printf("    %zu bytes differ at most in six frames, %u relief nodes, told %d times\n", apart, w.terrain->stats().relief_nodes, told);
    JAGE_CHECK(!plain.empty() && apart == 0 && w.terrain->stats().relief_nodes == 0u && told == 1);
}

JAGE_TEST(relief, the_plain_ground_draws_until_the_reliefs_programs_are_made) {
    auto dev = jage::test::create_native_device("terrain-relief-late");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev), at_once(*dev);
    JAGE_CHECK(w.open(kDepth, error, &hills) && at_once.open(kDepth, error, &hills));
    if (!error.empty()) return;
    const Vec3 eye{60, 9, 60}, to{64, 4, 64};
    Picture flat, raised, px;
    JAGE_CHECK(w.draw(eye, to, settings(false), flat, error) && at_once.draw(eye, to, settings(true), raised, error));
    w.rnd.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    // what turning the worker on changes is over before the relief is asked for
    for (int f = 0; f < 30; ++f) { (void)w.rnd.step_threaded_pipelines(); JAGE_CHECK(w.rnd.render_to_image(w.stage.world, settings(false), px, error)); }
    // the worker makes one program after the other: no frame shows a hole or half of the ground
    std::uint32_t frames = 0, other = 0, open = 0;
    for (; frames < 2000 && w.terrain->stats().relief_nodes == 0u; ++frames) {
        (void)w.rnd.step_threaded_pipelines();
        JAGE_CHECK(w.rnd.render_to_image(w.stage.world, settings(true), px, error));
        open += count(px, &cleared) != 0 ? 1u : 0u;
        if (w.terrain->stats().relief_nodes == 0u && px != flat) ++other;
    }
    for (int f = 0; f < 600 && (f < 2 || !w.terrain->relief_settled()); ++f) { JAGE_CHECK(w.rnd.render_to_image(w.stage.world, settings(true), px, error)); open += count(px, &cleared) != 0 ? 1u : 0u; }
    std::uint32_t moved = 0;
    for (std::size_t p = 0; p < std::min(px.size(), raised.size()); ++p) moved += std::abs(px[p] - raised[p]) > 2 ? 1u : 0u;
    std::printf("    the relief after %u frames, %u of them another picture than the plain ground, %u with a hole; %u bytes off the picture made at once\n", frames, other, open, moved);
    JAGE_CHECK(frames > 3u && frames < 2000u && other == 0u && open == 0u && moved * 1000 < px.size());
    w.rnd.set_threaded_pipelines(false);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Bug: a change of level asked ahead for the ground it drew, and the first picture had no ground where the next level draws it with another material.
JAGE_TEST(relief, a_change_of_the_level_keeps_the_ground_whose_relief_and_cells_turn) {
    auto dev = jage::test::create_native_device("terrain-relief-level");
    if (!dev || !takes_relief(*dev)) return;
    rn::RenderSettings levels[2] = {settings(true), settings(false)};
    levels[1].terrain_stochastic = false;
    for (const bool lowers : {true, false}) {
        const rn::RenderSettings &from = levels[lowers ? 0 : 1], &to = levels[lowers ? 1 : 0];
        std::string error;
        World w(*dev);
        JAGE_CHECK(w.open(ruts(kDepth), error, &hills, {-0.2f, -1, 0}, false, true));
        if (!error.empty()) return;
        Picture px;
        JAGE_CHECK(w.draw({60, 9, 60}, {64, 4, 64}, from, px, error) && count(px, &cleared) == 0u);
        w.rnd.set_threaded_pipelines(true, 0, 0);
        w.rnd.set_settings_wait(std::int64_t{600} * 1'000'000'000);
        std::uint32_t held = 0, open = 0, undrawn = 0;
        const auto frame = [&](const rn::RenderSettings& s) {
            JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error) && error.empty());
            open += count(px, &cleared) != 0u ? 1u : 0u;
            for (const rn::Bucket& b : w.rnd.buckets()) undrawn += b.undrawn ? 1u : 0u;
        };
        bool ready = false;
        for (const jage::test::HangDeadline limit(600); !ready && limit.open();) {
            ready = w.rnd.settings_ready(w.stage.world, to);
            frame(ready ? to : from);
            held += ready ? 0u : 1u;
        }
        std::printf("    %s: %u frames held, %u pictures with a hole, %u draws left out\n", lowers ? "down" : "up", held, open, undrawn);
        JAGE_CHECK(ready && held > 0u && open == 0u && undrawn == 0u && !w.rnd.stats().held_settings);
        w.rnd.set_threaded_pipelines(false);
        dev->wait_idle();
    }
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(relief, water_stands_level_in_every_hollow_and_a_deep_one_drains) {
    // a slope of 2 cm a point with two hollows of 6 cm and one of 60 cm
    constexpr std::uint32_t kSide = 64;
    std::vector<float> h(static_cast<std::size_t>(kSide) * kSide), own(h.size(), 0.5f), level, depth, share;
    const auto dent = [&](std::uint32_t cx, std::uint32_t cz, float by) {
        for (std::uint32_t z = cz - 5; z <= cz + 5; ++z)
            for (std::uint32_t x = cx - 5; x <= cx + 5; ++x) {
                const float dx = static_cast<float>(x) - static_cast<float>(cx), dz = static_cast<float>(z) - static_cast<float>(cz), d = std::sqrt(dx * dx + dz * dz) / 5.0f;
                if (d < 1) h[static_cast<std::size_t>(z) * kSide + x] -= by * (1 - d * d);
            }
    };
    for (std::uint32_t z = 0; z < kSide; ++z) for (std::uint32_t x = 0; x < kSide; ++x) h[static_cast<std::size_t>(z) * kSide + x] = 0.002f * static_cast<float>(x);
    dent(14, 14, 0.06f); dent(40, 20, 0.06f); dent(30, 46, 0.6f);
    tr::detail::relief_flood(h, own, kSide, level, depth, share);
    const auto at = [](std::uint32_t x, std::uint32_t z) { return static_cast<std::size_t>(z) * kSide + x; };
    std::uint32_t uneven = 0, wet = 0;
    for (const std::size_t middle : {at(14, 14), at(40, 20)})
        for (std::size_t p = 0; p < h.size(); ++p) {
            if (std::max(std::abs(static_cast<int>(p % kSide) - static_cast<int>(middle % kSide)), std::abs(static_cast<int>(p / kSide) - static_cast<int>(middle / kSide))) > 6 || depth[p] <= 0) continue;
            ++wet;
            uneven += std::fabs(level[p] - level[middle]) > 1e-6f ? 1u : 0u;
        }
    std::printf("    %u points under two hollows' levels, %u off their hollow's; depths %.3f, %.3f, of the deep one %.3f\n", wet, uneven, static_cast<double>(depth[at(14, 14)]), static_cast<double>(depth[at(40, 20)]), static_cast<double>(depth[at(30, 46)]));
    JAGE_CHECK(wet > 40u && uneven == 0u);
    JAGE_CHECK(depth[at(14, 14)] > 0.03f && depth[at(14, 14)] < 0.06f && depth[at(2, 2)] <= 0 && depth[at(30, 46)] < tr::detail::kReliefBasinDepth);
}

JAGE_TEST(relief, a_patch_moves_the_ground_along_its_way_and_joins_the_layers) {
    auto dev = jage::test::create_native_device("terrain-relief-patch");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    JAGE_CHECK(w.open(0, error));
    if (!error.empty()) return;
    // an image low along its middle, laid 2 m wide along x over a chunk's border
    std::vector<std::uint8_t> low(static_cast<std::size_t>(64) * 64 * 4, 255);
    for (std::size_t p = 0; p < low.size(); p += 4) { const std::size_t x = p / 4 % 64; low[p] = low[p + 1] = low[p + 2] = static_cast<std::uint8_t>(x >= 16 && x < 48 ? 0 : 128); }
    rn::GpuMaterial m;
    m.sampler = w.rnd.textures().sampler();
    m.parallax_map = w.rnd.textures().add_rgba8("relief-patch-height", 64, 64, low, false);
    rn::GroundPatchDraw d;
    d.material = w.rnd.materials().add("relief-patch", m, "lit.slang", false, false);
    d.depth = 0.2f; d.level = 128.0f / 255.0f; d.edge = 0.3f; d.repeat = 2;
    const std::vector<jage::schema::Vec3d> way{{58, 0, 62}, {70, 0, 62}};
    d.cuts = rn::ground_patch_cuts(way, 2);
    w.rnd.set_ground_patches({d});
    Picture px;
    const rn::RenderSettings s = settings(true);
    float ground = 0, middle = 0, beside = 0, border = 0;
    JAGE_CHECK(w.draw({62, 1.7f, 59}, {64, 0, 62}, s, px, error));
    (void)w.terrain->relief_height(64, 62, ground, middle);
    for (int f = 0; f < 8; ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
    JAGE_CHECK(w.terrain->relief_height(62.5, 62, ground, middle) && w.terrain->relief_height(64, 62, ground, border) && w.terrain->relief_height(62.5, 64, ground, beside));
    std::printf("    in the rut %.3f m, on the chunks' border %.3f, beside the patch %.3f\n", static_cast<double>(middle), static_cast<double>(border), static_cast<double>(beside));
    JAGE_CHECK(std::fabs(middle + 0.1f) < 0.005f && std::fabs(border + 0.1f) < 0.005f && std::fabs(beside) < 0.001f);
    w.rnd.set_ground_patches({});
    JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error) && w.terrain->stats().relief_nodes == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// A sunken floor is as bright with a pixel's steps as without them: they read the floor itself and no place a window of the fine field away
JAGE_TEST(relief, a_pixels_steps_read_the_ground_they_stand_on_at_every_distance) {
    auto dev = jage::test::create_native_device("terrain-relief-window");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    JAGE_CHECK(w.open(0, error));
    if (!error.empty()) return;
    rn::GpuMaterial m;
    m.sampler = w.rnd.textures().sampler();
    m.parallax_map = w.rnd.textures().add_rgba8("relief-floor-height", 4, 4, std::vector<std::uint8_t>(64, 0), false);
    rn::GroundPatchDraw d;
    d.material = w.rnd.materials().add("relief-floor", m, "lit.slang", false, false);
    d.depth = 0.06f; d.level = 0.5f; d.edge = 0.2f; d.repeat = 2;
    rn::RenderSettings steps = settings(true, 64), none = steps;
    none.terrain_relief_detail = 0;
    Picture px;
    for (const float away : {1.0f, 2.2f, 3.0f, 4.6f, 6.0f, 9.5f}) {
        const std::vector<jage::schema::Vec3d> way{{62.0 + static_cast<double>(away) - 0.8, 0, 60}, {62.0 + static_cast<double>(away) + 0.8, 0, 60}};
        d.cuts = rn::ground_patch_cuts(way, 1.6f);
        w.rnd.set_ground_patches({d});
        w.stage.world.get<rn::Camera>(w.stage.camera)->fov = 2;
        double light[2] = {};
        for (int k = 0; k < 2; ++k) {
            JAGE_CHECK(w.draw({62, 1.7f, 60}, {62 + away, -0.03f, 60}, k == 0 ? none : steps, px, error));
            for (int f = 0; f < 30; ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, k == 0 ? none : steps, px, error));
            for (std::size_t p = 0; p < px.size(); p += 4) light[k] += static_cast<double>(px[p]) + px[p + 1] + px[p + 2];
        }
        std::printf("    the floor %.1f m away: %.3f of its light with the steps, %.0f and %.0f without\n", static_cast<double>(away), light[1] / light[0], light[1], light[0]);
        JAGE_CHECK(std::fabs(light[1] / light[0] - 1) < 0.03);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// A shadow tile is drawn once and kept: in the frame of a change it waits for the pass that lays the new ground, however late that runs
JAGE_TEST(relief, the_shadow_kept_from_the_frame_of_a_change_holds_the_new_ground_behind_a_slow_producer) {
    auto dev = jage::test::create_native_device("terrain-relief-order");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    tr::test::SlowProducer sp;
    JAGE_CHECK(w.open(0, error) && tr::test::make_slow_producer(*dev, sp));
    if (!error.empty() || !sp.pipeline.valid()) return;
    rn::GpuMaterial m;
    m.sampler = w.rnd.textures().sampler();
    m.parallax_map = w.rnd.textures().add_rgba8("relief-order-height", 4, 4, std::vector<std::uint8_t>(64, 0), false);
    rn::GroundPatchDraw d;
    d.material = w.rnd.materials().add("relief-order", m, "lit.slang", false, false);
    d.depth = 0.06f; d.level = 0.5f; d.edge = 0.2f; d.repeat = 2;
    rn::RenderSettings s = settings(true, 64);
    s.terrain_relief_detail = 0;
    w.stage.world.get<rn::Camera>(w.stage.camera)->fov = 2;
    const auto lay = [&](double x) {
        const std::vector<jage::schema::Vec3d> way{{x - 0.8, 0, 60}, {x + 0.8, 0, 60}};
        d.cuts = rn::ground_patch_cuts(way, 1.6f);
        w.rnd.set_ground_patches({d});
    };
    Picture px[2];
    for (int slow = 0; slow < 2; ++slow) {
        lay(63);
        JAGE_CHECK(w.draw({62, 1.7f, 60}, {64.2f, -0.03f, 60}, s, px[slow], error));
        dev->wait_idle();
        lay(64.2);
        if (slow != 0) w.terrain->set_upload_prologue([&sp](r::CommandList& cl) {
            tr::test::record_slow_producer(sp, cl, 400000u);
            cl.use_resources(std::span<const r::TextureHandle>(&sp.target, 1), {});
        });
        JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px[slow], error));
        w.terrain->set_upload_prologue({});
        for (int f = 0; f < 4; ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px[slow], error));
    }
    double light[2] = {};
    for (int k = 0; k < 2; ++k) for (std::size_t p = 0; p + 3 < px[k].size(); p += 4) light[k] += static_cast<double>(px[k][p]) + px[k][p + 1] + px[k][p + 2];
    std::printf("    the floor's light %.0f, behind the slow producer %.0f; %zu bytes differ\n", light[0], light[1], differing(px[0], px[1]));
    JAGE_CHECK(light[0] > 64 * 64 && differing(px[0], px[1]) == 0u);
    JAGE_CHECK(dev->gpu_errors() == 0u);
    dev->destroy(sp.target);
    dev->destroy(sp.triangle);
    dev->destroy(sp.pipeline);
}

// The tiers without the points: a pixel's own steps through the heights, on the terrain's flat nodes
JAGE_TEST(relief, a_pixel_finds_the_edges_finer_than_the_points_and_their_shadow) {
    auto dev = jage::test::create_native_device("terrain-relief-pixels");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    // ruts of 12 cm in every 40 cm, 3 cm deep, the masks loaded for the heights alone
    World w(*dev), low(*dev);
    JAGE_CHECK(w.open(ruts(0.03f, 0.4f), error, &level_ground, {-0.2f, -1, 0}, true) && low.open(ruts(0.03f, 0.4f), error, &level_ground, {-0.8f, -0.6f, 0}, true));
    JAGE_CHECK(error.empty());
    if (!error.empty()) return;
    constexpr std::uint32_t kSize = 1024;
    rn::RenderSettings off = settings(false, kSize), on = settings(false, kSize);
    off.terrain_mask_maps = on.terrain_mask_maps = false;
    on.terrain_relief_detail = 6;
    const Vec3 eye{61.0f, 0.4f, 60}, to{62.6f, 0, 60};
    Picture flat, raised;
    JAGE_CHECK(w.draw(eye, to, off, flat, error) && w.draw(eye, to, on, raised, error));
    const tr::TerrainStats seen = w.terrain->stats();
    // the picture's lower half, 0.4 to 1.6 m away, against the share the exact ruts hide there; points of 4 mm and six steps lose up to 7 in 100
    const auto near_paper = [&](const char* where, const Picture& a, const Picture& b, double paper) {
        const std::uint32_t before = count(a, &red, kSize * kSize / 2), after = count(b, &red, kSize * kSize / 2);
        const double share = 1 - static_cast<double>(after) / std::max(before, 1u);
        std::printf("    red floor pixels %s: %u flat, %u by a pixel's steps, %.1f %% hidden, worked out %.1f %%\n", where, before, after, share * 100, paper * 100);
        return before > 3000u && std::fabs(share - paper) < 0.1;
    };
    JAGE_CHECK(near_paper("at a flat angle", flat, raised, hidden_floors(ruts(0.03f, 0.4f)[0], eye, to, 0, 0.4, static_cast<int>(kSize))) && count(raised, &cleared) == count(flat, &cleared));
    std::printf("    %u relief nodes, %llu bytes\n", seen.relief_nodes, static_cast<unsigned long long>(seen.relief_bytes));
    // the same angle down a hillside of 45 degrees
    World hill(*dev);
    Picture hill_flat, hill_raised;
    JAGE_CHECK(hill.open(ruts(0.1f, 0.4f), error, &hillside, {-0.2f, -1, 0}, true));
    const Vec3 up_there{61.717f, 22.283f, 60}, down_hill{60.869f, 20.869f, 60};
    JAGE_CHECK(hill.draw(up_there, down_hill, off, hill_flat, error) && hill.draw(up_there, down_hill, on, hill_raised, error));
    JAGE_CHECK(near_paper("down a hillside", hill_flat, hill_raised, hidden_floors(ruts(0.1f, 0.4f)[0], up_there, down_hill, 1, 22.283 - (61.717 - 40), static_cast<int>(kSize))));
    // from above, the sun 37 degrees high along x: a wall of 3 cm darkens 4 of the floor's 12 cm
    Picture lit, shaded;
    const Vec3 above{62, 1.2f, 60}, below{62.001f, 0, 60};
    JAGE_CHECK(low.draw(above, below, off, lit, error) && low.draw(above, below, on, shaded, error));
    const auto dark = [](const std::uint8_t* c) { return c[0] > c[1] && c[0] < 110; };
    const std::uint32_t floor = count(lit, &red), dark_flat = count(lit, dark), dark_raised = count(shaded, dark);
    std::printf("    %u floor pixels from above, dark ones %u flat and %u with the steps\n", floor, dark_flat, dark_raised);
    JAGE_CHECK(floor > 5000u && dark_flat * 100 < floor && dark_raised * 6 > floor);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Without the relief: a patch lies flat in every tier and leaves the ground beside it as it was, the low tier's layers meet by their heights
JAGE_TEST(relief, without_it_a_patch_lies_flat_and_the_low_tiers_layers_join_by_height) {
    auto dev = jage::test::create_native_device("terrain-relief-flat");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    // ruts in every 40 cm, beside them a blue layer without a depth from x = 62 on
    std::vector<tr::TerrainLayer> layers = ruts(0.06f, 0.4f);
    layers.push_back(ruts(0)[0]);
    layers[1].has_mask_mean = false;
    layers[1].mask = {};
    for (std::size_t p = 0; p < layers[1].albedo.pixels.size(); p += 4) { layers[1].albedo.pixels[p] = 20; layers[1].albedo.pixels[p + 1] = 20; layers[1].albedo.pixels[p + 2] = 230; }
    World w(*dev), high(*dev);
    JAGE_CHECK(high.open(layers, error, &level_ground, {-0.2f, -1, 0}) && w.open(std::move(layers), error, &level_ground, {-0.2f, -1, 0}, true));
    if (!error.empty()) return;
    std::vector<std::uint8_t> quads(static_cast<std::size_t>(66) * 66, 0);
    for (std::size_t q = 0; q < quads.size(); ++q) quads[q] = q % 66 >= 63 ? 1 : 0;
    JAGE_CHECK(w.terrain->update_surface(0, 0, {-1, -1, 64, 64}, quads, error) && high.terrain->update_surface(0, 0, {-1, -1, 64, 64}, quads, error));
    rn::RenderSettings off = settings(false, 512), low = off;
    off.terrain_mask_maps = low.terrain_mask_maps = false;
    low.terrain_relief_detail = 1;
    const auto mixed = [](const std::uint8_t* c) { return c[2] > 60 && std::max(c[0], c[1]) > 60; };
    const Vec3 above{62, 2, 50}, below{62.001f, 0, 50};
    Picture blended, joined;
    JAGE_CHECK(w.draw(above, below, off, blended, error) && w.draw(above, below, low, joined, error));
    const tr::TerrainStats seen = w.terrain->stats();
    std::printf("    pixels between two layers: %u blended, %u joined by height; %u nodes, %u tiles, %llu bytes\n", count(blended, mixed), count(joined, mixed), seen.relief_nodes, seen.relief_tiles, static_cast<unsigned long long>(seen.relief_bytes));
    const std::uint32_t apart = count(blended, mixed);
    JAGE_CHECK(apart > 5000u && count(joined, mixed) * 2 < apart);
    // a tier that reads the masks joins layers with a depth without the key, too, and every tier asks for it
    rn::RenderSettings wide = settings(false, 512);
    JAGE_CHECK(high.draw(above, below, wide, blended, error));
    wide.terrain_relief_detail = rn::RenderSettings{}.terrain_relief_detail;
    JAGE_CHECK(high.draw(above, below, wide, joined, error));
    std::printf("    with the masks: %u blended, %u joined by height at the default of %u\n", count(blended, mixed), count(joined, mixed), wide.terrain_relief_detail);
    JAGE_CHECK(count(blended, mixed) * 2 < apart && count(joined, mixed) * 2 < apart && differing(blended, joined) > 5000u);
    JAGE_CHECK(seen.relief_nodes > 0u && seen.relief_tiles == 0u && seen.relief_bytes < 1u << 20);
    // a white patch 20 m away, past every step's reach; the layers' border lies in a node of it
    const auto white = [](const std::uint8_t* c) { return std::min({c[0], c[1], c[2]}) > 120; };
    const Vec3 eye{54, 1.7f, 54}, to{54, 0, 34}, border{62, 2, 38}, under{62.001f, 0, 38};
    struct Tier { const char* name; World& world; rn::RenderSettings s; };
    for (Tier& t : std::vector<Tier>{{"low", w, low}, {"masks off", w, off}, {"masks", high, settings(false, 512)}}) {
        Picture bare, beside_bare, laid, beside;
        t.world.rnd.set_ground_patches({});
        JAGE_CHECK(t.world.draw(eye, to, t.s, bare, error) && t.world.draw(border, under, t.s, beside_bare, error));
        rn::GpuMaterial m;
        m.sampler = t.world.rnd.textures().sampler();
        m.base_map = t.world.rnd.textures().add_rgba8("relief-white", 4, 4, std::vector<std::uint8_t>(64, 255), true);
        m.parallax_map = t.world.rnd.textures().add_rgba8("relief-white-height", 4, 4, std::vector<std::uint8_t>(64, 128), false);
        rn::GroundPatchDraw d;
        d.material = t.world.rnd.materials().add("relief-white", m, "lit.slang", false, false);
        d.depth = 0.06f; d.level = 0.5f; d.edge = 0.2f; d.repeat = 2;
        const std::vector<jage::schema::Vec3d> way{{50, 0, 34}, {58, 0, 34}};
        d.cuts = rn::ground_patch_cuts(way, 3.0f);
        t.world.rnd.set_ground_patches({d});
        JAGE_CHECK(t.world.draw(eye, to, t.s, laid, error) && t.world.draw(border, under, t.s, beside, error));
        // the patch draws the ground with another program: its place moves in the last bits, one mask height of 1/256 may tip along a row
        int most = 0;
        std::size_t over = 0;
        for (std::size_t p = 0; p < std::min(beside.size(), beside_bare.size()); ++p) {
            const int moved = std::abs(static_cast<int>(beside[p]) - static_cast<int>(beside_bare[p]));
            most = std::max(most, moved);
            over += moved > 2 ? 1u : 0u;
        }
        std::printf("    %s: %u white pixels of a patch 20 m away, %u without it, %u nodes; beside it no byte moves by more than %d, %zu by more than 2\n", t.name, count(laid, white), count(bare, white), t.world.terrain->stats().relief_nodes, most, over);
        JAGE_CHECK(count(laid, white) > count(bare, white) + 700u && t.world.terrain->stats().relief_nodes > 0u && beside.size() == beside_bare.size() && (most <= 2 || (t.s.terrain_mask_maps && most <= 3 && over <= 512u)));
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(relief, a_layers_level_lies_on_the_terrains_own_ground_and_many_places_answer_at_once) {
    auto dev = jage::test::create_native_device("terrain-relief-level");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    Picture px;
    // the middle of a rut's floor and of the ground beside it
    for (const float level : {-1.0f, 0.0f, 1.0f}) {
        World w(*dev);
        std::vector<tr::TerrainLayer> layers = ruts(kDepth);
        layers[0].level = level;
        const float zero = level < 0 ? layers[0].mask_mean[2] : level;
        JAGE_CHECK(w.open(std::move(layers), error, &level_ground, {-0.2f, -1, 0}));
        if (!error.empty()) return;
        const rn::RenderSettings s = settings(true);
        float ground = 0, floor = 0, beside = 0;
        JAGE_CHECK(w.draw({62, 1.7f, 58}, {62, 0, 62}, s, px, error));
        for (int f = 0; f < 60 && (f < 4 || !w.terrain->relief_height(62, 62, ground, floor)); ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        JAGE_CHECK(w.terrain->relief_height(62, 62, ground, floor) && w.terrain->relief_height(64, 62, ground, beside));
        std::printf("    level %.2f: the rut's floor %.3f m, the ground beside it %.3f m\n", static_cast<double>(level), static_cast<double>(floor), static_cast<double>(beside));
        JAGE_CHECK(std::fabs(floor + zero * kDepth) < 0.004f && std::fabs(beside - (1 - zero) * kDepth) < 0.004f);
        if (level >= 0) continue;
        // 60 things that ask where the drawn ground lies under them
        float sum = 0;
        (void)jage::test::timing_bound("60 places asked for the drawn ground", jage::test::Bound::AtMost, 0.1, "ms", [&] {
            const std::int64_t start = jage::platform::monotonic_ns();
            for (int k = 0; k < 60; ++k) { float h = 0; if (w.terrain->relief_height(58.0 + 0.13 * k, 60.0 + 0.05 * k, ground, h)) sum += h; }
            const double ms = static_cast<double>(jage::platform::monotonic_ns() - start) / 1e6;
            std::printf("    60 places in %.4f ms, their sum %.3f m\n", ms, static_cast<double>(sum));
            return ms;
        });
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Bug: how far a place lay from the camera was measured to its height in the scene's frame, so under a Flat origin 200 m up no relief was answered.
JAGE_TEST(relief, a_flat_worlds_origin_changes_no_answer_about_the_drawn_ground) {
    auto dev = jage::test::create_native_device("terrain-relief-origin");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    Picture px;
    float floor[2] = {}, beside[2] = {};
    for (const std::size_t moved : {std::size_t{0}, std::size_t{1}}) {
        World w(*dev);
        JAGE_CHECK(w.open(kDepth, error));
        if (!error.empty()) return;
        const Vec3 at = moved != 0 ? Vec3{-1000, 200, 3000} : Vec3{0, 0, 0};
        jage::scene::SceneOrigin& origin = *w.stage.world.get<jage::scene::SceneOrigin>(w.stage.world.create<jage::scene::SceneOrigin>());
        origin.space = jage::scene::WorldSpace::Flat;
        origin.ecef = {static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z)};
        const rn::RenderSettings s = settings(true);
        float ground = -1, height = 0;
        JAGE_CHECK(w.draw({62 - at.x, 1.7f - at.y, 58 - at.z}, {62 - at.x, -at.y, 62 - at.z}, s, px, error));
        for (int f = 0; f < 60 && (f < 4 || !w.terrain->relief_height(62, 62, ground, height)); ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        JAGE_CHECK(w.terrain->relief_height(62, 62, ground, floor[moved]) && w.terrain->relief_height(64, 62, ground, beside[moved]) && std::fabs(ground) < 0.001f);
    }
    std::printf("    a rut's floor %.3f m and the ground beside it %.3f m, under an origin 200 m up %.3f and %.3f m\n", static_cast<double>(floor[0]), static_cast<double>(beside[0]), static_cast<double>(floor[1]), static_cast<double>(beside[1]));
    JAGE_CHECK(floor[0] < -0.05f && std::fabs(floor[1] - floor[0]) < 0.004f && std::fabs(beside[1] - beside[0]) < 0.004f);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(relief, a_layer_without_a_normal_image_takes_one_from_its_heights) {
    std::string error;
    std::vector<tr::TerrainLayer> layers = ruts(kDepth);
    tr::detail::LayerArrays flat, tilted;
    tr::TerrainMaterial m;
    m.compression = tr::LayerCompression::None;
    m.layers = ruts(0);
    JAGE_CHECK(tr::detail::build_layer_arrays(m, 256, true, flat, error, true));
    layers[0].normal = {};
    m.layers = layers;
    JAGE_CHECK(tr::detail::build_layer_arrays(m, 256, true, tilted, error, true) && error.empty());
    JAGE_CHECK(flat.normal.size() == 1 && tilted.normal.size() == 1);
    if (flat.normal.size() != 1 || tilted.normal.size() != 1) return;
    // the wall at 1.4 m rises towards lower x, the one at 2.6 m towards higher x
    const auto x_at = [](const jage::assets::TextureBlob& b, float metres) { return static_cast<int>(b.mips.front().bytes[(128 * 256 + static_cast<std::size_t>(metres / kRepeat * 256)) * 4]); };
    const int left = x_at(tilted.normal[0], 1.37f), right = x_at(tilted.normal[0], 2.63f), middle = x_at(tilted.normal[0], 2.0f);
    std::printf("    the normal's x at the walls %d and %d, on the floor %d; without a depth %d\n", left, right, middle, x_at(flat.normal[0], 1.37f));
    JAGE_CHECK(left > 170 && right < 85 && std::abs(middle - 128) <= 1 && std::abs(x_at(flat.normal[0], 1.37f) - 128) <= 1);
}

// A tier that shrinks its layers to 128 texels keeps the heights of the layers with a depth, and no other mask
JAGE_TEST(relief, a_tier_without_masks_loads_the_heights_alone_at_their_own_size) {
    std::string error;
    rn::RenderSettings low;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::renderer_profile_defaults("low"), low, issues);
    tr::TerrainMaterial m;
    m.compression = tr::LayerCompression::None;
    m.layers = ruts(kDepth);
    m.layers.push_back(ruts(0)[0]);
    tr::take_masks(m, low, true);
    tr::detail::LayerArrays out;
    JAGE_CHECK(m.mask_maps && m.heights_only && tr::detail::build_layer_arrays(m, 128, false, out, error, m.mask_maps) && error.empty());
    JAGE_CHECK(out.mask.size() == 1 && out.albedo.size() == 2 && out.albedo[0].width == 128u && out.records[0].has_mask != 0 && out.records[1].has_mask == 0);
    if (out.mask.size() == 1) JAGE_CHECK(out.mask[0].width == kTexels);
    // a world without depths loads none there, and one whose shading reads masks loads all of them
    tr::take_masks(m, low, false);
    JAGE_CHECK(!m.mask_maps);
    tr::take_masks(m, rn::RenderSettings{}, true);
    JAGE_CHECK(m.mask_maps && !m.heights_only && tr::detail::build_layer_arrays(m, 0, false, out, error, m.mask_maps) && out.mask.size() == 2);
}

// The cells that shift and turn a layer's pattern move its heights with its colours
JAGE_TEST(relief, the_heights_follow_the_colours_through_the_stochastic_cells) {
    auto dev = jage::test::create_native_device("terrain-relief-cells");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    Picture px;
    for (const bool stochastic : {false, true}) {
        World w(*dev);
        JAGE_CHECK(w.open(ruts(0.06f, 1.0f), error, &level_ground, {-0.2f, -1, 0}, false, stochastic));
        if (!error.empty()) return;
        rn::RenderSettings s = settings(true);
        s.terrain_stochastic = stochastic;
        const Vec3 eye{62, 3, 60};
        JAGE_CHECK(w.draw(eye, {62.001f, 0, 60}, s, px, error));
        float ground = 0, h = 0;
        for (int f = 0; f < 60 && (f < 4 || !w.terrain->relief_height(62, 60, ground, h)); ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        // the picture's up is the world's x, its right the world's z
        const float half = 3 * std::tan(3.14159265f / 6);
        std::uint32_t low = 0, high = 0, other = 0, turned = 0;
        for (std::uint32_t y = 70; y < 186; ++y)
            for (std::uint32_t x = 70; x < 186; ++x) {
                const auto at = [&](std::uint32_t u, std::uint32_t v) { return red(&px[(static_cast<std::size_t>(v) * 256 + u) * 4]); };
                const bool floor = at(x, y);
                if (at(x - 2, y) != floor || at(x + 2, y) != floor || at(x, y - 2) != floor || at(x, y + 2) != floor) continue;
                const float wx = eye.x + (0.5f - (static_cast<float>(y) + 0.5f) / 256) * 2 * half, wz = eye.z + ((static_cast<float>(x) + 0.5f) / 256 - 0.5f) * 2 * half;
                if (!w.terrain->relief_height(static_cast<double>(wx), static_cast<double>(wz), ground, h)) continue;
                (floor ? low : high) += 1;
                other += floor != (h < 0) ? 1u : 0u;
                turned += floor != (ground_height(wx * kRepeat) < 0.5f) ? 1u : 0u;
            }
        std::printf("    stochastic %s: %u places on a floor, %u beside, %u of them at the other height; %u off the plain repeat\n", stochastic ? "on" : "off", low, high, other, turned);
        JAGE_CHECK(low > 1000u && high > 1000u && other * 50 < low + high && (turned * 10 > low + high) == stochastic);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// A crater: an entity with a GroundPatch and no Spline, made at a place known at run time and taken away again
JAGE_TEST(relief, a_crater_comes_with_its_entity_and_leaves_with_it) {
    auto dev = jage::test::create_native_device("terrain-relief-crater");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    JAGE_CHECK(w.open(0, error));
    if (!error.empty()) return;
    // the pit dark, the rim white, the ground around it grey and see-through
    constexpr std::uint32_t kSide = 128;
    std::vector<std::uint8_t> height(static_cast<std::size_t>(kSide) * kSide * 4, 255), colour(height.size(), 90);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / kSide * 3.0f - 1.5f, v = (static_cast<float>(y) + 0.5f) / kSide * 3.0f - 1.5f, r = std::sqrt(u * u + v * v);
            const std::size_t p = (static_cast<std::size_t>(y) * kSide + x) * 4;
            height[p] = height[p + 1] = height[p + 2] = static_cast<std::uint8_t>(r < 0.6f ? 0 : r < 1.0f ? 255 : 128);
            colour[p + 3] = r < 1.2f ? 255 : 0;
        }
    rn::GpuMaterial m;
    m.sampler = w.rnd.textures().sampler();
    m.parallax_map = w.rnd.textures().add_rgba8("crater-height", kSide, kSide, height, false);
    m.base_map = w.rnd.textures().add_rgba8("crater-colour", kSide, kSide, colour, true);
    m.flags |= rn::kAlphaClip;
    w.rnd.bind_material(0xC1, w.rnd.materials().add("crater", m, "lit.slang", false, false));
    const rn::RenderSettings s = settings(true);
    jage::ecs::World& world = w.stage.world;
    Picture px, plain;
    const Vec3 eye{61, 1.7f, 57}, to{62, 0, 60};
    JAGE_CHECK(w.draw(eye, to, s, plain, error));
    float ground = 0, pit = 0, rim = 0, beside = 0;
    for (int shot = 0; shot < 2; ++shot) {
        const double x = 62.0 + 0.5 * shot, z = 60.0;
        const jage::ecs::Entity crater = world.create<jage::scene::Transform, jage::scene::LocalToWorld, jage::spline::GroundPatch>();
        jage::spline::GroundPatch& g = *world.get<jage::spline::GroundPatch>(crater);
        g.material.id = 0xC1; g.width = g.length = g.repeat = 3; g.depth = 0.1f; g.level = 128.0f / 255.0f; g.edge = 0.4f;
        world.get<jage::scene::Transform>(crater)->position = {static_cast<float>(x), 0, static_cast<float>(z)};
        world.get<jage::scene::LocalToWorld>(crater)->value = jage::scene::Mat4::translation(static_cast<float>(x), 0, static_cast<float>(z));
        int frames = 0;
        for (bool lies = false; frames < 60 && !lies; ++frames) {
            JAGE_CHECK(w.rnd.render_to_image(world, s, px, error));
            jage::spline::sync_render(w.rnd, world);
            lies = w.terrain->relief_height(x, z, ground, pit) && w.terrain->relief_height(x + 0.8, z, ground, rim) && w.terrain->relief_height(x + 1.45, z, ground, beside) && pit < -0.045f && rim > 0.045f;
        }
        std::printf("    crater %d after %d frames: its pit %.3f m, its rim %.3f, beside it %.3f\n", shot + 1, frames, static_cast<double>(pit), static_cast<double>(rim), static_cast<double>(beside));
        JAGE_CHECK(frames < 30 && std::fabs(pit + 0.05f) < 0.003f && std::fabs(rim - 0.05f) < 0.003f && std::fabs(beside) < 0.003f && px != plain);
        world.destroy(crater);
        jage::spline::sync_render(w.rnd, world);
        int gone = 0;
        do JAGE_CHECK(w.rnd.render_to_image(world, s, px, error)); while (++gone < 30 && px != plain);
        const bool asked = w.terrain->relief_height(x, z, ground, pit);
        std::printf("    taken away: the plain picture after %d frames; %zu patches, %u relief nodes, %zu bytes off it, %s\n", gone, w.rnd.ground_patches().size(), w.terrain->stats().relief_nodes, differing(px, plain), asked ? "still answered" : "no answer");
        JAGE_CHECK(w.rnd.ground_patches().empty() && w.terrain->stats().relief_nodes == 0u && px == plain && !asked);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

namespace {
namespace rd = tr::detail;
// A field whose windows around a place hold all their tiles, places in samples
std::unique_ptr<rd::ReliefField> whole_field(double x, double z) {
    auto f = std::make_unique<rd::ReliefField>();
    f->plan = rd::relief_plan(1.0, 0.016f, 48, 90);
    f->fine = rd::detail_plan(1.0, 8, 48);
    const auto fill = [&](std::array<std::int32_t, 2>& at, std::vector<std::array<std::int32_t, 2>>& held, std::uint32_t below, std::int32_t side) {
        const double tile = static_cast<double>(1u << below) / rd::kReliefTile;
        at = {static_cast<std::int32_t>(std::floor(x * tile + 0.5)) - side / 2, static_cast<std::int32_t>(std::floor(z * tile + 0.5)) - side / 2};
        held.resize(static_cast<std::size_t>(side) * static_cast<std::size_t>(side));
        for (std::int32_t tz = at[1]; tz < at[1] + side; ++tz) for (std::int32_t tx = at[0]; tx < at[0] + side; ++tx) held[static_cast<std::size_t>((tz & (side - 1)) * side + (tx & (side - 1)))] = {tx, tz};
    };
    for (std::uint32_t u = 0; u < f->plan.rings; ++u) fill(f->at[u], f->held[u], f->plan.rings - u, rd::kReliefTiles);
    for (std::uint32_t u = 0; u < f->fine.levels; ++u) { fill(f->detail_at[u], f->detail_held[u], f->fine.below - u, rd::kDetailTiles); f->detail_old[u].assign(f->detail_held[u].size(), 0); }
    return f;
}
// How many tiles wait to be composed anew, and how many of `whole`'s lie over the rects
struct Marked { std::size_t open = 0, over = 0; };
Marked marked(const rd::ReliefField& f, const rd::ReliefField& whole, const std::vector<tr::TileRect>& rects) {
    Marked n;
    const auto over = [&](const std::array<std::int32_t, 2>& h, std::uint32_t below) {
        const auto tile = [&](std::int32_t q) { return static_cast<std::int32_t>(std::floor(static_cast<double>(q) * (1u << below) / rd::kReliefTile)); };
        return std::ranges::any_of(rects, [&](const tr::TileRect& r) { return h[0] >= tile(r.x0) && h[0] <= tile(r.x1) && h[1] >= tile(r.z0) && h[1] <= tile(r.z1); });
    };
    for (std::uint32_t u = 0; u < f.plan.rings; ++u)
        for (std::size_t k = 0; k < f.held[u].size(); ++k) { n.open += f.held[u][k][0] == INT32_MIN ? 1u : 0u; n.over += over(whole.held[u][k], f.plan.rings - u) ? 1u : 0u; }
    for (std::uint32_t u = 0; u < f.fine.levels; ++u)
        for (std::size_t k = 0; k < f.detail_held[u].size(); ++k) { n.open += f.detail_old[u][k]; n.over += over(whole.detail_held[u][k], f.fine.below - u) ? 1u : 0u; }
    return n;
}
}  // namespace

// Acceptance: a patch that comes or goes composes the ground under itself anew, not under the trail beside it
JAGE_TEST(relief, a_crater_marks_its_own_ground_alone_beside_a_long_trail) {
    std::vector<tr::TileRect> trail, both;
    for (std::int32_t k = 0; k < 1000; ++k) trail.push_back({k / 2 - 1, 98, k / 2 + 2, 102});
    both = trail;
    const tr::TileRect crater{250, 104, 254, 108};
    both.push_back(crater);
    const rd::PatchPieces way{11, 0, 1000}, pit{12, 1000, 1}, alone{12, 0, 1};
    const std::vector<rd::PatchPieces> one{way}, two{way, pit}, turned{pit, way};
    std::vector<tr::TileRect> came, went, over;
    const std::int64_t t0 = jage::platform::monotonic_ns();
    rd::relief_changed(one, trail, two, both, came);
    const auto whole = whole_field(252, 100), f = whole_field(252, 100);
    for (const tr::TileRect& t : came) (void)rd::relief_mark(*f, t);
    const std::int64_t t1 = jage::platform::monotonic_ns();
    rd::relief_changed(two, both, one, trail, went);
    rd::relief_changed(two, both, turned, both, over);
    const Marked n = marked(*f, *whole, {crater});
    std::printf("    a crater beside 500 m of trail: %zu rects, %zu tiles to compose of %zu under it; the fields' marks with the lists took %.3f ms\n", came.size(), n.open, n.over, static_cast<double>(t1 - t0) * 1e-6);
    JAGE_CHECK(came.size() == 1 && went.size() == 1 && n.over > 0 && n.open == n.over);
    // two that change places are both looked at again where one lies over the other
    JAGE_CHECK(!over.empty());
    // of two alike one goes: its own ground
    std::vector<tr::TileRect> twin;
    rd::relief_changed(std::vector<rd::PatchPieces>{alone, alone}, std::vector<tr::TileRect>{crater}, std::vector<rd::PatchPieces>{alone}, std::vector<tr::TileRect>{crater}, twin);
    JAGE_CHECK(twin.size() == 1);
    // ground no window reaches marks none
    JAGE_CHECK(!rd::relief_mark(*whole, {5000, 5000, 5010, 5010}) && rd::relief_mark(*whole, crater));
}

JAGE_TEST(relief, the_frames_own_camera_finds_a_place_when_two_others_hold_both) {
    std::vector<std::unique_ptr<rd::ReliefField>> fields;
    for (const std::uint64_t camera : {1ull, 2ull}) { fields.push_back(whole_field(0, 0)); fields.back()->camera = camera; fields.back()->used = 10; }
    JAGE_CHECK(rd::relief_place(fields, 3, true, 10) < 2u && rd::relief_place(fields, 3, false, 10) == rd::kReliefFull);
    // one that rested gives its place to any camera
    fields[1]->used = 8;
    JAGE_CHECK(rd::relief_place(fields, 3, false, 10) == 1u);
    // a flat one holds none
    fields[1]->plan = {}; fields[1]->fine = rd::detail_plan(1.0, 1, 48);
    fields[1]->used = 10;
    JAGE_CHECK(!fields[1]->raised() && rd::relief_place(fields, 3, false, 10) == rd::kReliefFree);
}

namespace {
rn::GroundPatchDraw image_patch(World& w, const char* name, const std::vector<std::uint8_t>& height, std::uint32_t side, std::uint8_t grey) {
    rn::GpuMaterial m;
    m.sampler = w.rnd.textures().sampler();
    m.base_map = w.rnd.textures().add_rgba8(std::string(name) + "-colour", 4, 4, std::vector<std::uint8_t>(64, grey), true);
    m.parallax_map = w.rnd.textures().add_rgba8(std::string(name) + "-height", side, side, height, false);
    rn::GroundPatchDraw d;
    d.material = w.rnd.materials().add(name, m, "lit.slang", false, false);
    d.level = 0.5f; d.edge = 0.2f; d.repeat = 3;
    return d;
}
}  // namespace

// Acceptance: a minimap and a mirror take nothing from the player's view, and each of the three shows the patch
JAGE_TEST(relief, two_target_cameras_and_the_screens_all_show_a_patch) {
    auto dev = jage::test::create_native_device("terrain-relief-cameras");
    if (!dev || !takes_relief(*dev)) return;
    const auto white = [](const std::uint8_t* c) { return std::min({c[0], c[1], c[2]}) > 120; };
    for (const bool raised : {false, true}) {
        std::string error;
        World w(*dev);
        JAGE_CHECK(w.open(0, error));
        if (!error.empty()) return;
        rn::GroundPatchDraw d = image_patch(w, "cameras-white", std::vector<std::uint8_t>(64, 255), 4, 255);
        d.depth = 0.06f;
        d.cuts = rn::ground_patch_cuts(std::vector<jage::schema::Vec3d>{{50, 0, 46}, {58, 0, 46}}, 3.0f);
        w.rnd.set_ground_patches({d});
        rn::RenderSettings s = settings(raised);
        if (!raised) s.terrain_relief_detail = 1;
        const Vec3 eye{54, 1.7f, 54}, to{54, 0, 44};
        tr::detail::aim(w.stage, eye, to);
        std::uint64_t maps[2] = {};
        jage::ecs::Entity cameras[2];
        for (int k = 0; k < 2; ++k) {
            maps[k] = w.rnd.create_render_texture(k == 0 ? "relief/map" : "relief/mirror", 128, 128);
            cameras[k] = w.stage.world.create<jage::scene::Transform, rn::Camera>();
            *w.stage.world.get<jage::scene::Transform>(cameras[k]) = *w.stage.world.get<jage::scene::Transform>(w.stage.camera);
            *w.stage.world.get<rn::Camera>(cameras[k]) = *w.stage.world.get<rn::Camera>(w.stage.camera);
            w.stage.world.get<rn::Camera>(cameras[k])->target_texture.id = maps[k];
        }
        w.stage.world.advance_tick();
        Picture px;
        JAGE_CHECK(w.draw(eye, to, s, px, error));
        std::uint32_t seen[2] = {};
        for (int k = 0; k < 2; ++k) {
            jage::assets::Image shot;
            JAGE_CHECK(w.rnd.read_render_texture(maps[k], shot));
            // the texture reads back in linear floats
            const float* c = reinterpret_cast<const float*>(shot.pixels.data());
            for (std::size_t p = 0; p + 15 < shot.pixels.size(); p += 16, c += 4) seen[k] += std::min({c[0], c[1], c[2]}) > 0.19f ? 1u : 0u;
        }
        float ground = 0, h = 0;
        for (int f = 0; raised && f < 60 && !w.terrain->relief_height(54, 46, ground, h); ++f) JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        std::printf("    %s: %u white pixels in the player's view, %u and %u in the two others; the ground there %.3f m up\n", raised ? "raised" : "flat", count(px, white), seen[0], seen[1], static_cast<double>(h));
        JAGE_CHECK(count(px, white) > 1000u && seen[0] > 250u && seen[1] > 250u);
        JAGE_CHECK(raised ? std::fabs(h - 0.03f) < 0.003f : w.terrain->stats().relief_bytes < 1u << 20);
        if (raised) continue;
        // one typed ten kilometres wide is left out by itself
        rn::GroundPatchDraw wide = d;
        wide.cuts = rn::ground_patch_cuts(std::vector<jage::schema::Vec3d>{{0, 0, -5000}, {0, 0, 5000}}, 10000.0f);
        w.rnd.set_ground_patches({wide, d});
        JAGE_CHECK(w.draw(eye, to, s, px, error) && count(px, white) > 1000u && w.terrain->stats().relief_bytes < 1u << 20);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// A crate that goes beyond the relief's points: the rects drawn where it stood take the ground from where their level took it
JAGE_TEST(relief, a_crate_gone_beyond_the_points_leaves_its_level_the_ground_it_had) {
    auto dev = jage::test::create_native_device("terrain-relief-rects");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    World w(*dev);
    JAGE_CHECK(w.open(kDepth, error, &teeth, {-0.8f, -0.3f, -0.5f}));
    if (!error.empty()) return;
    rn::RenderSettings s = settings(true);
    s.contact_shadows = rn::ContactShadowsTier::Off;  // they keep a history over frames
    s.terrain_relief_distance = 6;
    s.terrain_lod_distance = 24;
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    const std::uint32_t cube = w.rnd.meshes().add_primitive("terrain-relief/crate", rn::make_cube(1));
    const std::uint64_t lit = w.rnd.create_material("terrain-relief/crate-lit", rn::RuntimeMaterial("Lit"));
    std::size_t apart = 0;
    std::uint32_t whole = 0, rects = 0, nodes = 0;
    for (int k = 0; k < 3; ++k) {
        const Vec3 eye{40.0f + 1.7f * static_cast<float>(k), 4, 40}, to{eye.x, 0, 58};
        const jage::ecs::Entity crate = w.stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
        w.stage.world.get<jage::scene::Transform>(crate)->position = {eye.x, 1, 58};
        w.stage.world.get<jage::scene::Transform>(crate)->scale = {2, 2, 2};
        rn::MeshRenderer* mr = w.stage.world.get<rn::MeshRenderer>(crate);
        mr->mesh.id = 413301; mr->material.id = lit;
        w.rnd.bind_mesh(mr->mesh.id, cube);
        w.stage.world.advance_tick();
        Picture px, ref;
        JAGE_CHECK(w.draw(eye, to, s, px, error) && w.rnd.render_to_image(w.stage.world, s, px, error) && w.rnd.stats().sun_shadow_views_rendered == 0);
        w.stage.world.destroy(crate);
        w.stage.world.advance_tick();
        JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
        for (const rn::ShadowView& v : w.rnd.shadow_views()) {
            if (v.kind != 0 || v.layer == 2) continue;
            whole += !v.strip && v.render ? 1u : 0u;
            rects += v.rect && v.render ? 1u : 0u;
        }
        nodes += w.terrain->stats().relief_nodes;
        JAGE_CHECK(w.rnd.render_to_image(w.stage.world, u, ref, error));
        apart += differing(px, ref);
    }
    std::printf("    three crates gone: %u levels drawn whole, %u rects, %u nodes of the relief; %zu bytes apart from the uncached pictures\n", whole, rects, nodes, apart);
    JAGE_CHECK(whole == 0u && rects >= 3u && nodes > 0u && apart == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Water lies under the snow, and a graph that keeps its ground dry keeps the hollows dry too
JAGE_TEST(relief, snow_covers_a_patchs_water_and_a_graph_keeps_its_hollows_dry) {
    auto dev = jage::test::create_native_device("terrain-relief-snow");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    // a bowl of 10 cm and 1.2 m around its middle
    constexpr std::uint32_t kSide = 128;
    std::vector<std::uint8_t> bowl(static_cast<std::size_t>(kSide) * kSide * 4, 255);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / kSide * 3.0f - 1.5f, v = (static_cast<float>(y) + 0.5f) / kSide * 3.0f - 1.5f;
            const std::size_t p = (static_cast<std::size_t>(y) * kSide + x) * 4;
            bowl[p] = bowl[p + 1] = bowl[p + 2] = static_cast<std::uint8_t>(127.5f * std::min((u * u + v * v) / 1.44f, 1.0f) + 0.5f);
        }
    const auto lay = [&](World& w, float water) {
        rn::GroundPatchDraw d = image_patch(w, "bowl", bowl, kSide, 120);
        d.depth = 0.2f; d.water = water;
        d.cuts = rn::ground_patch_cuts(std::vector<jage::schema::Vec3d>{{62, 0, 58.5}, {62, 0, 61.5}}, 3.0f);
        w.rnd.set_ground_patches({d});
    };
    const auto most = [](const Picture& a, const Picture& b) {
        int m = a.size() == b.size() ? 0 : 255;
        for (std::size_t p = 0; p < std::min(a.size(), b.size()); ++p) m = std::max(m, std::abs(static_cast<int>(a[p]) - static_cast<int>(b[p])));
        return m;
    };
    const rn::RenderSettings s = settings(true);
    const Vec3 eye{62, 1.7f, 57}, to{62, 0, 60};
    {
        World w(*dev);
        JAGE_CHECK(w.open(0, error));
        if (!error.empty()) return;
        rn::FrameOverride::LyingSnow& snow = w.rnd.frame_override().snow;
        snow.height = -10; snow.steepest = 0.6428f; snow.whole = 0.7660f; snow.towards[0] = 0.6f; snow.towards[1] = 0.8f;
        Picture px[2][2];
        for (int covered = 0; covered < 2; ++covered)
            for (int water = 0; water < 2; ++water) {
                snow.amount = static_cast<float>(covered);
                lay(w, 0.8f * static_cast<float>(water));
                JAGE_CHECK(w.draw(eye, to, s, px[covered][water], error));
            }
        std::printf("    a bowl with and without its water: %zu bytes apart when bare, by at most %d under the snow\n", differing(px[0][0], px[0][1]), most(px[1][0], px[1][1]));
        JAGE_CHECK(differing(px[0][0], px[0][1]) > 5000u && differing(px[0][0], px[1][0]) > 5000u && most(px[1][0], px[1][1]) <= 1);
    }
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    const jage::test::TempDir folder("terrain-relief-graph", true);
    for (const bool dry : {false, true}) {
        const std::string name = dry ? "dry" : "open";
        sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
        std::string surface, puddle;
        JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), surface, error));
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, surface, 0, b, 0, error));
        if (dry) JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Puddle", puddle, error) && sg::set_input(g, puddle, 0, j::Value(0.0), error));
        const auto file = [&](const char* kind) { return name + kind; };
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(folder.path(), file(".shadergraph.json")), g.write()));
        JAGE_CHECK(jage::platform::write_text(jage::platform::join(folder.path(), file(".material.json")), R"({"shader":"ShaderGraph","graph":")" + file(".shadergraph.json") + R"(","properties":{}})"));
        World w(*dev);
        w.surface = file(".material.json");
        w.assets = folder.path();
        JAGE_CHECK(w.open(0, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        lay(w, 0);
        Picture before, rained;
        JAGE_CHECK(w.draw(eye, to, s, before, error));
        w.rnd.frame_override().wet.share = 0.9f;
        JAGE_CHECK(w.draw(eye, to, s, rained, error));
        std::printf("    a terrain graph %s: puddles move %zu bytes, by at most %d\n", dry ? "that keeps its ground dry" : "without a word on puddles", differing(before, rained), most(before, rained));
        JAGE_CHECK(dry ? most(before, rained) <= 1 : differing(before, rained) > 5000u);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

namespace {
std::uint32_t layers_sampler(rn::Renderer& rnd, const char* key) {
    const rn::MaterialStore& store = rnd.materials();
    const std::uint32_t handle = store.find(key);
    return handle == rn::MaterialStore::kNoMaterial ? handle : store.record(handle)->splat_sampler;
}
// When the filtering goes from each texture's own to forced: with the relief drawn already, with the first drawn frame, or before the relief is on
enum class Forced : std::uint8_t { Drawn, FirstFrame, BeforeRelief };
struct Refiltered { Picture px; float floor = 0; std::uint32_t before = 0, after = 0, other = ~0u, relief = 0; std::size_t made = 0; };
// Ground composed after that change. `taken`: a clamping sampler made in between has the number the change set free.
bool refilter(r::Device& dev, bool taken, Forced when, Refiltered& out, std::string& error) {
    World w(dev);
    const Vec3 eye{40, 1.2f, 60}, to{45, 0, 60};
    if (!w.open(kDepth, error)) return false;
    out.before = layers_sampler(w.rnd, "terrain-1-material");
    rn::RenderSettings s = settings(when != Forced::BeforeRelief);
    if (when != Forced::FirstFrame && !w.draw(eye, to, s, out.px, error)) return false;
    s.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    if (!w.draw(eye, to, s, out.px, error)) return false;
    for (std::uint32_t f = 0; f <= dev.frames_in_flight(); ++f) if (!w.rnd.render_to_image(w.stage.world, s, out.px, error)) return false;
    out.after = layers_sampler(w.rnd, "terrain-1-material");
    std::vector<r::SamplerHandle> others;
    r::SamplerDesc edge;
    edge.u = edge.v = edge.w = r::AddressMode::ClampToEdge;
    while (taken && others.size() < 8 && out.other != out.before) {
        others.push_back(dev.create_sampler(edge));
        out.other = dev.bindless_index(others.back());
    }
    out.made = others.size();
    s = settings(true);
    s.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    // 44 m on: every tile near the camera is composed anew
    bool ok = w.draw({84, 1.2f, 60}, {89, 0, 60}, s, out.px, error), answered = false;
    // the middle of a rut's floor
    float ground = 0;
    for (int f = 0; ok && f < 60 && (f < 4 || !answered); ++f) {
        ok = w.rnd.render_to_image(w.stage.world, s, out.px, error);
        answered = w.terrain->relief_height(86, 60, ground, out.floor);
    }
    out.relief = layers_sampler(w.rnd, "terrain-1-relief");
    dev.wait_idle();
    for (const r::SamplerHandle h : others) dev.destroy(h);
    return ok && answered;
}
void refiltered_ground_keeps_its_picture(Forced when) {
    auto dev = jage::test::create_native_device("terrain-relief-filtering");
    if (!dev || !takes_relief(*dev)) return;
    std::string error;
    Refiltered plain, taken;
    JAGE_CHECK(refilter(*dev, false, when, plain, error) && refilter(*dev, true, when, taken, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::printf("    the layers' sampler %u became %u, the last of %zu new ones took %u, the relief's materials name %u; a floor at %.3f m, without them %.3f; %zu bytes differ, red pixels %u and %u\n", taken.before,
                taken.after, taken.made, taken.other, taken.relief, static_cast<double>(taken.floor), static_cast<double>(plain.floor), differing(plain.px, taken.px), count(taken.px, &red), count(plain.px, &red));
    JAGE_CHECK(taken.after != taken.before && taken.other == taken.before);
    JAGE_CHECK(plain.relief == plain.after && taken.relief == taken.after);
    JAGE_CHECK(plain.floor < -0.1f && std::fabs(plain.floor - taken.floor) < 0.001f && count(plain.px, &red) > 500u);
    JAGE_CHECK(differing(plain.px, taken.px) == 0u);
    JAGE_CHECK(dev->gpu_errors() == 0u);
}
}  // namespace

// The filtering goes from enable to force, one more sampler is made, the camera walks on: the new tiles read their layers as before
JAGE_TEST(relief, tiles_composed_after_the_filtering_was_forced_read_their_layers_as_before) { refiltered_ground_keeps_its_picture(Forced::Drawn); }
JAGE_TEST(relief, a_start_whose_first_frame_forces_the_filtering_keeps_the_grounds_grain) { refiltered_ground_keeps_its_picture(Forced::FirstFrame); }
JAGE_TEST(relief, a_relief_switched_on_after_the_filtering_was_forced_draws_its_layers_as_before) { refiltered_ground_keeps_its_picture(Forced::BeforeRelief); }

// On texture slots a far terrain makes materials of its own from what its near one's were made of
JAGE_TEST(relief, a_far_terrain_paired_after_the_filtering_was_forced_reads_with_its_near_ones_sampler) {
    auto dev = jage::test::create_gles_device(r::DeviceClass::Gl31, "a far terrain's own materials");
    if (!dev) return;
    std::string error;
    World w(*dev);
    Picture px;
    rn::RenderSettings s = settings(false);
    JAGE_CHECK(w.open(kDepth, error) && w.draw({40, 1.2f, 60}, {45, 0, 60}, s, px, error));
    const std::uint32_t before = layers_sampler(w.rnd, "terrain-1-material");
    s.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    JAGE_CHECK(w.rnd.render_to_image(w.stage.world, s, px, error));
    jage::scene::WorldGrid coarse = w.tiles.grid();
    coarse.cell *= 2;
    coarse.count_x = coarse.count_z = 1;
    tr::TerrainMaterial m;
    m.layers = ruts(kDepth);
    m.compression = tr::LayerCompression::None;
    const auto far_r = tr::TerrainRenderer::create(w.rnd, w.tiles.terrain(), coarse, 1, m, error);
    JAGE_CHECK(far_r != nullptr && far_r->set_far(*w.terrain, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const std::uint32_t near_now = layers_sampler(w.rnd, "terrain-1-material"), far_now = layers_sampler(w.rnd, "terrain-2-material");
    std::printf("    the near terrain's sampler %u became %u, the far one names %u\n", before, near_now, far_now);
    JAGE_CHECK(near_now != before && far_now == near_now);
}
