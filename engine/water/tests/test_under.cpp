#include "jage/renderer/scene_clipmap_scene.hpp"
// water.render.under, the view inside the water (manual 37, "Underwater"): the camera's way through the surface, the water's fog, the
// window overhead, the caustics from above and below, the shafts, a camera in a dry volume, a lake, and the frame after a dive.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"
#include "../../renderer/tests/velocity_reader.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
using jage::scene::Transform;
using Vec3 = jage::schema::Vec3;
using Tier = rn::WaterWeatherTier;

namespace {
constexpr std::uint32_t kW = 256, kH = 144;
constexpr float kFloor = -5;
constexpr Tier kTiers[3] = {Tier::Low, Tier::Medium, Tier::High};
constexpr const char* kTierName[4] = {"auto", "low", "medium", "high"};

struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    e::World w;
    e::Entity body, camera;
    std::vector<std::uint64_t> meshes, materials;
    ~Rig() {
        if (!r) return;
        for (const std::uint64_t m : meshes) (void)r->destroy_mesh(m);
        for (const std::uint64_t m : materials) (void)r->destroy_material(m);
        wa::detach_renderer(*r);
    }
    [[nodiscard]] bool slots() const { return dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots; }
};
std::uint64_t material(Rig& g, const char* shader, jage::schema::Color colour) {
    rn::RuntimeMaterial m(shader);
    (void)m.set_color("_BaseColor", colour);
    if (std::string_view(shader) == "Lit") (void)m.set_float("_Smoothness", 0);
    g.materials.push_back(g.r->create_material("under-" + std::to_string(g.materials.size()), m));
    return g.materials.back();
}
// a flat quad from a corner along two edges, facing their cross product
bool quad(Rig& g, Vec3 at, Vec3 u, Vec3 v, std::uint64_t mat) {
    const std::uint64_t id = g.r->create_mesh("under-quad-" + std::to_string(g.meshes.size()));
    g.meshes.push_back(id);
    rn::DynamicMesh* dm = g.r->dynamic_mesh(id);
    if (dm == nullptr) return false;
    const auto add = [](Vec3 a, Vec3 b) { return Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; };
    const Vec3 n{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(std::vector<Vec3>{at, add(at, u), add(at, v), add(add(at, u), v)});
    (void)dm->set_normals(std::vector<Vec3>(4, {n.x / l, n.y / l, n.z / l}));
    (void)dm->set_tangents(std::vector<jage::schema::Vec4>(4, {1, 0, 0, 1}));
    (void)dm->set_uvs(0, std::vector<jage::schema::Vec2>{{0, 0}, {1, 0}, {0, 1}, {1, 1}});
    dm->set_submesh_count(1);
    (void)dm->set_indices(std::vector<std::uint32_t>{0, 1, 2, 2, 1, 3}, 0);
    const e::Entity m = g.w.create<Transform, rn::MeshRenderer>();
    g.w.get<rn::MeshRenderer>(m)->mesh.id = rn::Renderer::submesh_id(id, 0);
    g.w.get<rn::MeshRenderer>(m)->material.id = mat;
    return true;
}
// a floor 5 m under a calm sea at y 0 (or a lake 80 m wide), the sun 50 degrees up; the camera looks along -z
bool rig(Rig& g, const char* floor_shader, jage::schema::Color floor, bool lake = false) {
    g.dev = jage::test::create_native_device("water-under-test", false, "the view inside the water");
    if (!g.dev) return false;
    g.r = std::make_unique<rn::Renderer>(*g.dev);
    std::string error;
    if (!g.r->init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return false; }
    wa::attach_renderer(*g.r);
    wa::link_water_components();
    rn::link_renderer_components();
    g.camera = g.w.create<Transform, rn::Camera>();
    rn::Camera& c = *g.w.get<rn::Camera>(g.camera);
    c.main = true;
    c.fov = 60;
    c.near_plane = 0.3f;
    c.far_plane = 2000;
    const e::Entity sun = g.w.create<Transform, rn::Light>();
    g.w.get<Transform>(sun)->rotation = {-0.42261826f, 0, 0, 0.90630779f};
    g.w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*g.w.get<rn::Light>(sun), 1);
    g.w.get<rn::Light>(sun)->shadows = false;
    rn::Environment& env = *g.w.get<rn::Environment>(g.w.create<rn::Environment>());
    env.ambient_mode = rn::AmbientMode::Trilight;
    env.ambient_sky_color = {0.3f, 0.4f, 0.5f, 1};
    env.ambient_equator_color = {0.2f, 0.25f, 0.3f, 1};
    env.ambient_ground_color = {0.05f, 0.05f, 0.05f, 1};
    if (!quad(g, {-150, kFloor, 150}, {300, 0, 0}, {0, 0, -300}, material(g, floor_shader, floor))) return false;
    if (lake) {
        g.body = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(g.body)->position = {0, kFloor / 2, 0};
        g.w.get<wa::Water>(g.body)->size = {80, -kFloor, 80};
        return true;
    }
    g.body = g.w.create<Transform, wa::Ocean>();
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.preset = wa::OceanPreset::Calm;
    o.weather = wa::WeatherLink::Manual;
    o.foam = 0;
    return true;
}
rn::RenderSettings settings(Tier tier, std::uint32_t msaa = 1) {
    rn::RenderSettings s;
    s.width = kW;
    s.height = kH;
    s.msaa = msaa;
    s.time_seconds = 12;
    s.post = false;
    s.water_weather_tier = tier;
    return s;
}
void look(Rig& g, Vec3 at, float pitch) {
    const float half = pitch * 3.14159265f / 360;
    g.w.get<Transform>(g.camera)->position = at;
    g.w.get<Transform>(g.camera)->rotation = {std::sin(half), 0, 0, std::cos(half)};
}
using Picture = std::vector<std::uint8_t>;
// two frames of one moment: the ground reads the water's values of the frame before
bool draw(Rig& g, Tier tier, Picture& px, int frames = 2, std::uint32_t msaa = 1) {
    std::string error;
    for (int k = 0; k < frames; ++k)
        if (!g.r->render_to_image(g.w, settings(tier, msaa), px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    return px.size() == std::size_t{kW} * kH * 4;
}
// a new renderer's first frames leave the water out until its programs are made
bool warm(Rig& g) {
    Picture px;
    look(g, {0, 3, 0}, -30);
    return draw(g, Tier::Low, px, 3);
}
double linear(std::uint8_t v) { const double c = v / 255.0; return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
struct Mean { double r = 0, g = 0, b = 0; [[nodiscard]] double luma() const { return 0.2126 * r + 0.7152 * g + 0.0722 * b; } };
Mean mean(const Picture& px, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    Mean m;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) { const std::uint8_t* p = &px[(std::size_t{y} * kW + x) * 4]; m.r += linear(p[0]); m.g += linear(p[1]); m.b += linear(p[2]); }
    const double n = static_cast<double>((x1 - x0) * (y1 - y0));
    return {m.r / n, m.g / n, m.b / n};
}
double spread(const Picture& px, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    const double middle = mean(px, x0, y0, x1, y1).g;
    double s = 0;
    for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x) { const double d = linear(px[(std::size_t{y} * kW + x) * 4 + 1]) - middle; s += d * d; }
    return std::sqrt(s / static_cast<double>((x1 - x0) * (y1 - y0))) / std::max(middle, 1e-6);
}
double apart(const Picture& a, const Picture& b) {
    double s = 0;
    for (std::size_t i = 0; i < a.size(); ++i) s += std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
    return s / static_cast<double>(a.size()) * 4 / 3;
}
// the pixels of a red floor no water lies in front of
std::size_t bare(const Picture& px) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < px.size(); i += 4) n += linear(px[i]) > 0.35 && px[i + 1] < 60 ? 1u : 0u;
    return n;
}
}  // namespace

// A crest that stands before farther water leaves no sample of a multisampled pixel to the red floor behind both.
JAGE_TEST(under, a_crest_leaves_no_gap_to_the_water_behind_it) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.preset = wa::OceanPreset::Swell;
    o.clarity = 0.5f;
    JAGE_CHECK(warm(g));
    for (const Tier tier : kTiers) {
        std::size_t gaps = 0;
        for (const float x : {0.0f, 30.0f, 60.0f, 90.0f}) {
            look(g, {x, 3, 0}, -8);
            Picture px;
            if (!draw(g, tier, px, 2, 4)) { JAGE_CHECK(false); return; }
            for (std::size_t i = std::size_t{kW} * (kH / 2) * 4; i < px.size(); i += 4) gaps += linear(px[i]) > linear(px[i + 1]) + 0.05 ? 1u : 0u;
        }
        std::printf("    %s: %zu pixels show the floor along the crests\n", kTierName[static_cast<int>(tier)], gaps);
        JAGE_CHECK(gaps == 0);
    }
}

// Beside the window the surface mirrors the ground: a white floor and a black one tell at every tier, also where the mirrored ray leaves
// the picture.
JAGE_TEST(under, the_surface_mirrors_the_ground_beside_the_window) {
    Rig white, black;
    if (!rig(white, "Unlit", {1, 1, 1, 1}) || !rig(black, "Unlit", {0, 0, 0, 1})) return;
    if (white.slots()) return;
    JAGE_CHECK(warm(white) && warm(black));
    for (const Tier tier : kTiers) {
        double seen[2][3] = {};
        for (Rig* g : {&white, &black}) {
            wa::Ocean& o = *g->w.get<wa::Ocean>(g->body);
            o.clarity = 20;
            o.shafts = 0;
            o.underwater_distortion = 0;
            look(*g, {0, -2, 0}, 0);
            Picture px;
            if (!draw(*g, tier, px)) { JAGE_CHECK(false); return; }
            const std::uint32_t y0 = kH / 8, y1 = kH / 4;
            const std::uint32_t x[4] = {0, kW / 12, kW - kW / 12, kW};
            for (int k = 0; k < 3; ++k) seen[g == &black ? 1 : 0][k] = mean(px, x[k], y0, x[k + 1], y1).luma();
        }
        const double left = seen[0][0] - seen[1][0], middle = seen[0][1] - seen[1][1], right = seen[0][2] - seen[1][2];
        std::printf("    %s: the white floor adds %.4f at the left border, %.4f between, %.4f at the right one\n", kTierName[static_cast<int>(tier)], left, middle, right);
        JAGE_CHECK(middle > 0.02 && left > 0.3 * middle && right > 0.3 * middle);
    }
}

// Acceptance: a camera that sinks through the sea by 2 cm steps shows at every height and tier the air over the line and the water under it.
// The red floor under 5 m of turbid water shows nowhere, and no step changes the picture more than the line's own way over it.
JAGE_TEST(under, a_camera_crosses_the_surface_without_a_hole_or_a_jump) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    g.w.get<wa::Ocean>(g.body)->clarity = 2;
    for (const Tier tier : kTiers) {
        Picture px, before;
        std::size_t holes = 0;
        double widest = 0, at = 0;
        std::uint32_t seen = 0;
        constexpr int kSteps = 60;
        for (int k = kSteps; k >= -kSteps; --k) {
            const float y = 0.02f * static_cast<float>(k);
            look(g, {0, y, 0}, 0);
            if (!draw(g, tier, px, k == kSteps ? 3 : 1)) { JAGE_CHECK(false); return; }
            seen |= 1u << static_cast<std::uint32_t>(wa::render_stats(*g.r).lens);
            holes += bare(px);
            if (!before.empty() && apart(px, before) > widest) { widest = apart(px, before); at = static_cast<double>(y); }
            before = px;
        }
        std::printf("    %s: %zu pixels of the bare floor, the widest step %.2f levels at %.2f m, lens states %u\n", kTierName[static_cast<std::size_t>(tier)], holes, widest, at, seen);
        JAGE_CHECK(holes == 0 && seen == 7 && widest < 12);
    }
    JAGE_CHECK(jage::rhi::gpu_error_text(*g.dev).empty());
}

// Acceptance: a sea in view asks the pipelines of a camera in the water ahead, so the frames of the first dive draw them and ask none
JAGE_TEST(under, the_first_dive_waits_for_no_pipeline) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    g.w.get<wa::Ocean>(g.body)->clarity = 2;
    look(g, {0, 3, 0}, -30);
    g.r->set_threaded_pipelines(true, 0, 50'000'000);
    Picture px;
    int frames = 0, settled = 0;
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && settled < 5; ++frames) {
        if (!draw(g, Tier::High, px, 1)) { JAGE_CHECK(false); return; }
        settled = wa::render_stats(*g.r).surfaces > 0 && g.r->threaded_jobs_unfinished() == 0 ? settled + 1 : 0;
        jage::platform::sleep_ns(5'000'000);
    }
    const std::uint64_t asked = g.r->threaded_jobs_asked();
    std::size_t holes = 0;
    std::uint32_t seen = 0;
    for (const float y : {0.05f, -0.05f, -0.6f, -2.0f, -0.05f, 3.0f}) {
        look(g, {0, y, 0}, y > 1 ? -30.0f : 0.0f);
        if (!draw(g, Tier::High, px, 1)) { JAGE_CHECK(false); return; }
        seen |= 1u << static_cast<std::uint32_t>(wa::render_stats(*g.r).lens);
        holes += bare(px);
    }
    std::printf("    settled after %d frames with %llu jobs; the dive asked %llu more and showed %zu pixels of the bare floor, lens states %u\n", frames, static_cast<unsigned long long>(asked),
                static_cast<unsigned long long>(g.r->threaded_jobs_asked() - asked), holes, seen);
    JAGE_CHECK(asked > 0 && g.r->threaded_jobs_asked() == asked && holes == 0 && seen == 7);
    g.r->set_threaded_pipelines(false);
}

// A camera that gets under water without an approach (a jump from high up, into another body, a start below) never loses the surface: until
// the views from below can draw, the surface from above stays. A red ceiling over the water shows where nothing covers it.
JAGE_TEST(under, a_jump_under_water_keeps_the_surface) {
    struct Way { const char* name; float from; bool second, start, hold = false; };
    for (const Way way : {Way{"from 60 m over the sea", 60, false, false}, Way{"into a second lake", 3, true, false},
                          Way{"a start below", 0, false, true}, Way{"a start below without screen reflection", 0, false, true, true}}) {
        Rig g;
        if (!rig(g, "Unlit", {0, 0, 0, 1}, way.second)) return;
        if (g.slots()) return;
        const std::uint64_t red = material(g, "Unlit", {0.9f, 0.02f, 0.02f, 1});
        const float x = way.second ? 300.0f : 0.0f;
        JAGE_CHECK(quad(g, {x - 100, 6, -100}, {200, 0, 0}, {0, 0, 200}, red));
        if (way.second) {
            g.w.get<wa::Water>(g.body)->clarity = 0.5f;
            const e::Entity other = g.w.create<Transform, wa::Water>();
            g.w.get<Transform>(other)->position = {x, kFloor / 2, 0};
            *g.w.get<wa::Water>(other) = *g.w.get<wa::Water>(g.body);
        } else {
            g.w.get<wa::Ocean>(g.body)->clarity = 0.5f;
        }
        g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        Picture px;
        const jage::test::HangDeadline deadline(120.0);
        look(g, {0, way.from, 0}, -80);
        for (int settled = 0; !way.start && deadline.open() && settled < 5;) {
            if (!draw(g, Tier::High, px, 1)) { JAGE_CHECK(false); return; }
            const bool made = g.r->step_threaded_pipelines();
            settled = wa::render_stats(*g.r).surfaces > 0 && !made && g.r->programs_in_making() == 0 ? settled + 1 : 0;
        }
        if (way.start) {  // the ceiling is on the screen when the first water of the world comes
            g.w.set_enabled(g.body, false);
            look(g, {x, -2, 0}, 60);
            for (bool more = true; more && deadline.open();) {
                if (!draw(g, Tier::High, px, 1)) { JAGE_CHECK(false); return; }
                more = g.r->step_threaded_pipelines() || bare(px) == 0;
            }
            JAGE_CHECK(bare(px) == px.size() / 4);
            g.w.set_enabled(g.body, true);
        }
        if (way.second) {  // the far lake's views are made once, not again and again
            JAGE_CHECK(draw(g, Tier::High, px, 300));
            std::printf("    %u view materials for two bodies after 300 frames\n", wa::render_stats(*g.r).views_made);
            JAGE_CHECK(wa::render_stats(*g.r).views_made == 6);
        }
        look(g, {x, -2, 0}, 60);
        std::optional<jage::test::MakersHeld> waves;
        if (way.hold) {
            wa::set_screen_reflection(*g.r, false);
            waves.emplace(*g.dev);
        }
        // the worker makes one pipeline a frame: a start shows the ceiling alone, then through the surface from above, and at last the view
        // inside; what a frame showed the next ones keep
        int frames = 0, before = 0, lost = 0, empty = 0;
        bool saw_waves = false;
        for (bool covered = !way.start; deadline.open() && (wa::render_stats(*g.r).lens != rn::WaterLens::Under || frames < 10); ++frames) {
            if (!draw(g, Tier::High, px, 1)) { JAGE_CHECK(false); return; }
            const std::size_t red_pixels = bare(px);
            const bool open = way.start ? red_pixels == px.size() / 4 : red_pixels > 0;
            const auto water = wa::render_stats(*g.r);
            if (way.hold && !open && water.lens == rn::WaterLens::Air && (waves || (!saw_waves && water.table_size > 0))) {
                const auto centre = (kH / 2 * kW + kW / 2) * 4;
                std::printf("    first %s surface at frame %d: %zu ceiling pixels, centre RGB %d %d %d\n",
                            waves ? "flat" : "wavy", frames, red_pixels, px[centre], px[centre + 1], px[centre + 2]);
                JAGE_CHECK((water.table_size == 0) == waves.has_value() && water.reflection == 0);
                JAGE_CHECK(linear(px[centre]) > 0.35 && px[centre + 1] < 60);
                saw_waves = water.table_size > 0;
                waves.reset();
            }
            if (way.start && red_pixels == 0 && water.lens != rn::WaterLens::Under) {
                ++empty;
                const auto& stats = g.r->stats();
                const auto centre = (kH / 2 * kW + kW / 2) * 4;
                std::printf("    missing ceiling at frame %d, centre RGB %d %d %d, draws %u, transparent %u, kept %u, stand-ins %u\n",
                            frames, px[centre], px[centre + 1], px[centre + 2], stats.draws, stats.transparent_draws, stats.kept_forms, stats.stand_in_draws);
            }
            covered = covered || (red_pixels > 0 && !open);
            before += covered ? 0 : 1;
            lost += covered && open ? 1 : 0;
            if (!way.hold || waves || saw_waves) (void)g.r->step_threaded_pipelines();
        }
        std::printf("    %s: %d frames, %d of them without the surface, %d before its first pipeline, %d without the ceiling shown before\n", way.name, frames, lost, before, empty);
        JAGE_CHECK(lost == 0 && empty == 0 && wa::render_stats(*g.r).lens == rn::WaterLens::Under);
        if (way.start) JAGE_CHECK(wa::render_stats(*g.r).early_frames > 0 && before > 0);
        if (way.hold) JAGE_CHECK(!waves && saw_waves);
        g.r->set_threaded_pipelines(false);
    }
}

// The pre-pass tells the side a surface is seen from, on every backend alike: over the surface each is above, under it each below
JAGE_TEST(under, the_side_of_the_surface_is_told_right) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    JAGE_CHECK(warm(g));
    for (const float y : {0.12f, -0.12f}) {
        look(g, {0, y, 0}, y > 0 ? -5.0f : 5.0f);
        Picture px;
        std::vector<float> depth;
        std::uint32_t w = 0, h = 0;
        JAGE_CHECK(draw(g, Tier::High, px) && wa::render_stats(*g.r).lens == rn::WaterLens::AtSurface && wa::read_front_depth(*g.r, depth, w, h, true));
        std::size_t above = 0, below = 0;
        for (const float d : depth) { above += d > 0 && d < 1e29f ? 1u : 0u; below += d < 0 ? 1u : 0u; }
        std::printf("    at %.2f m: %zu pixels see the surface from above, %zu from below\n", static_cast<double>(y), above, below);
        JAGE_CHECK(y > 0 ? above > depth.size() / 8 && below == 0 : below > depth.size() / 32 && above == 0);
    }
}

// Over the water the view inside records no pass and has no target; at the surface it does
JAGE_TEST(under, a_camera_in_the_air_records_nothing_of_it) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    JAGE_CHECK(warm(g));
    Picture px;
    const auto at = [&](float y) { look(g, {0, y, 0}, -30); JAGE_CHECK(draw(g, Tier::High, px)); return wa::render_stats(*g.r); };
    const wa::RenderStats air = at(3), surface = at(0), under = at(-2), again = at(3);
    std::printf("    draws %u, %u, %u, %u, lens passes %u, %u, %u, %u, lens map %u, %u bytes\n", air.under_draws, surface.under_draws, under.under_draws, again.under_draws, air.lens_passes, surface.lens_passes,
                under.lens_passes, again.lens_passes, air.lens_bytes, surface.lens_bytes);
    JAGE_CHECK(air.under_draws == 0 && air.lens_passes == 0 && air.lens_bytes == 0 && again.under_draws == 0 && again.lens_passes == 0);
    JAGE_CHECK(surface.under_draws == 3 && surface.lens_passes == 1 && surface.lens_bytes > 0 && under.under_draws == 2 && under.lens_passes == 0);
}

// Acceptance: under water what is far fades into the water by its clarity, red first, and the light falls with the depth.
JAGE_TEST(under, the_waters_fog_takes_what_is_far) {
    Rig white, black;
    if (!rig(white, "Unlit", {1, 1, 1, 1}) || !rig(black, "Unlit", {0, 0, 0, 1})) return;
    if (white.slots()) return;
    JAGE_CHECK(warm(white) && warm(black));
    for (const Tier tier : kTiers) {
        Mean kept[2];
        for (const int far : {0, 1}) {
            Mean m[2];
            for (Rig* g : {&white, &black}) {
                wa::Ocean& o = *g->w.get<wa::Ocean>(g->body);
                o.clarity = 6;
                o.shafts = 0;
                o.underwater_distortion = 0;
                look(*g, {0, far != 0 ? -2.0f : -4.0f, 0}, -90);
                Picture px;
                if (!draw(*g, tier, px)) { JAGE_CHECK(false); return; }
                JAGE_CHECK(wa::render_stats(*g->r).lens == rn::WaterLens::Under);
                m[g == &black ? 1 : 0] = mean(px, kW / 2 - 8, kH / 2 - 8, kW / 2 + 8, kH / 2 + 8);
            }
            kept[far] = {m[0].r - m[1].r, m[0].g - m[1].g, m[0].b - m[1].b};
        }
        // 2 m more of water: exp(-2.2 / 6 * 2), exp(-0.8 / 6 * 2), exp(-0.55 / 6 * 2)
        const double r = kept[1].r / kept[0].r, gr = kept[1].g / kept[0].g, b = kept[1].b / kept[0].b;
        std::printf("    %s: the floor's contrast over 2 m more of water: %.3f %.3f %.3f (0.480 0.766 0.832)\n", kTierName[static_cast<std::size_t>(tier)], r, gr, b);
        JAGE_CHECK(std::fabs(r - 0.480) < 0.03 && std::fabs(gr - 0.766) < 0.03 && std::fabs(b - 0.832) < 0.03);
    }
}

// Acceptance: from below the sky stands in a window overhead, and beside it the surface mirrors the darker water.
JAGE_TEST(under, the_sky_stands_in_a_window_overhead) {
    Rig g;
    if (!rig(g, "Unlit", {0.1f, 0.1f, 0.1f, 1})) return;
    if (g.slots()) return;
    JAGE_CHECK(warm(g));
    g.w.get<rn::Camera>(g.camera)->fov = 120;
    g.w.get<wa::Ocean>(g.body)->clarity = 30;
    for (const Tier tier : kTiers) {
        look(g, {0, -3, 0}, 90);
        Picture px;
        if (!draw(g, tier, px)) { JAGE_CHECK(false); return; }
        // the window ends 48.6 degrees off the vertical: 47 rows and columns from the middle at this field of view
        const Mean in = mean(px, kW / 2 - 25, kH / 2 - 25, kW / 2 + 25, kH / 2 + 25), left = mean(px, 0, 0, 40, kH), right = mean(px, kW - 40, 0, kW, kH);
        std::printf("    %s: %.3f in the window, %.3f and %.3f beside it\n", kTierName[static_cast<std::size_t>(tier)], in.luma(), left.luma(), right.luma());
        JAGE_CHECK(in.luma() > 1.3 * left.luma() && in.luma() > 1.3 * right.luma());
    }
}

// Acceptance: the caustics draw a pattern on the floor, seen from below at every tier and from above at Medium and High, and keep its mean light.
// At 0 the picture from above keeps its bits whatever the underwater values say.
JAGE_TEST(under, caustics_light_the_floor_from_above_and_below) {
    Rig g;
    if (!rig(g, "Lit", {0.6f, 0.55f, 0.45f, 1})) return;
    if (g.slots()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.clarity = 40;
    o.preset = wa::OceanPreset::Tropical;
    o.shafts = 0;
    for (const Tier tier : kTiers) {
        for (const bool above : {false, true}) {
            look(g, {0, above ? 3.0f : -2.0f, 0}, -90);
            Picture off, on, still;
            o.caustics = 0;
            const bool drew = draw(g, tier, off);
            o.shafts = 1;
            o.underwater_distortion = 1;
            const bool again = above ? draw(g, tier, still) : true;
            o.shafts = 0;
            o.underwater_distortion = 0;
            o.caustics = 1;
            if (!drew || !again || !draw(g, tier, on)) { JAGE_CHECK(false); return; }
            const double flat = spread(off, 0, 0, kW, kH), bright = spread(on, 0, 0, kW, kH), light = mean(on, 0, 0, kW, kH).g / mean(off, 0, 0, kW, kH).g;
            std::printf("    %s from %s: spread %.4f without caustics, %.4f with, mean light %.3f\n", kTierName[static_cast<std::size_t>(tier)], above ? "above" : "below", flat, bright, light);
            if (above && tier == Tier::Low) JAGE_CHECK(on == off);
            else JAGE_CHECK(bright > flat + 0.05 && light > 0.8 && light < 1.3);
            if (above) JAGE_CHECK(still == off);
        }
    }
}

// Acceptance: the shafts change a view towards the sun at Medium and High and nothing at Low; a dive leaves the picture from above as it was.
JAGE_TEST(under, shafts_stand_in_the_water_and_a_dive_leaves_no_trace) {
    Rig g;
    if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1})) return;
    if (g.slots()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.clarity = 25;
    for (const Tier tier : kTiers) {
        Picture first, last, off, on;
        look(g, {0, 4, 0}, -10);
        if (!draw(g, tier, first, 2)) { JAGE_CHECK(false); return; }
        look(g, {0, -3, 0}, 30);
        g.w.get<Transform>(g.camera)->rotation = {0, 0.96592583f, 0.25881905f, 0};
        o.shafts = 0;
        const bool drew = draw(g, tier, off);
        o.shafts = 1;
        if (!drew || !draw(g, tier, on)) { JAGE_CHECK(false); return; }
        o.shafts = 0.5f;
        look(g, {0, 4, 0}, -10);
        if (!draw(g, tier, last, 2)) { JAGE_CHECK(false); return; }
        std::printf("    %s: the shafts change the picture by %.3f levels\n", kTierName[static_cast<std::size_t>(tier)], apart(off, on));
        JAGE_CHECK(first == last && (tier == Tier::Low ? off == on : apart(off, on) > 0.5));
    }
}

// Acceptance: a camera in a volume the sea stays out of is in air to the volume's end: the floor inside keeps the bits it has without a sea,
// the floor outside lies in the water's fog.
JAGE_TEST(under, a_camera_in_a_dry_volume_sees_the_water_beyond_it) {
    Rig g, bare_world;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1}) || !rig(bare_world, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    JAGE_CHECK(warm(g));
    bare_world.w.destroy(bare_world.body);
    g.w.get<wa::Ocean>(g.body)->clarity = 2;
    const e::Entity box = g.w.create<Transform, wa::WaterExcluder>();
    g.w.get<Transform>(box)->position = {0, -4, 0};
    g.w.get<wa::WaterExcluder>(box)->size = {12, 4, 12};
    for (const Tier tier : kTiers) {
        Picture px, dry;
        for (Rig* q : {&g, &bare_world}) look(*q, {0, -3, 0}, -20);
        if (!draw(g, tier, px) || !draw(bare_world, tier, dry)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(wa::render_stats(*g.r).lens == rn::WaterLens::DryVolume);
        // the floor 2 m under the eye: a row's distance, 6 m the volume's end
        const double tan_half = std::tan(30.0 * 3.14159265 / 180);
        std::size_t inside = 0, changed = 0, outside = 0, unfogged = 0;
        for (std::uint32_t y = 0; y < kH; ++y) {
            const double down = 20.0 * 3.14159265 / 180 + std::atan(((y + 0.5) / kH * 2 - 1) * tan_half);
            if (down <= 0.02) continue;
            const double z = 2 / std::tan(down);
            const std::size_t i = (std::size_t{y} * kW + kW / 2) * 4;
            if (z < 5.8) { ++inside; changed += std::equal(&px[i], &px[i] + 4, &dry[i]) ? 0u : 1u; }
            if (z > 9 && z < 60) { ++outside; unfogged += linear(px[i]) > 0.5 * linear(dry[i]) ? 1u : 0u; }
        }
        std::printf("    %s: %zu rows of floor inside, %zu changed, %zu outside, %zu without the water's fog\n", kTierName[static_cast<std::size_t>(tier)], inside, changed, outside, unfogged);
        JAGE_CHECK(inside > 40 && changed == 0 && outside > 8 && unfogged == 0);
    }
}

// Acceptance: a lake's water has the same view: its own clarity and colours, its own surface.
JAGE_TEST(under, a_lake_is_seen_from_inside) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1}, true)) return;
    if (g.slots()) return;
    g.w.get<wa::Water>(g.body)->clarity = 1.5f;
    for (const Tier tier : kTiers) {
        Picture px;
        std::uint32_t seen = 0;
        std::size_t holes = 0;
        constexpr int kSteps = 20;
        for (int k = kSteps; k >= -kSteps; --k) {
            look(g, {0, 0.06f * static_cast<float>(k), 0}, 0);
            if (!draw(g, tier, px, k == kSteps ? 3 : 1)) { JAGE_CHECK(false); return; }
            seen |= 1u << static_cast<std::uint32_t>(wa::render_stats(*g.r).lens);
            // 40 m to the lake's end: the floor behind it is dry and shows over the bank
            for (std::uint32_t y = kH / 2 + 12; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) { const std::size_t i = (std::size_t{y} * kW + x) * 4; holes += linear(px[i]) > 0.35 && px[i + 1] < 60 ? 1u : 0u; }
        }
        std::printf("    %s: %zu pixels of the bare floor, lens states %u\n", kTierName[static_cast<std::size_t>(tier)], holes, seen);
        JAGE_CHECK(holes == 0 && seen == 7);
    }
}

// Inside a lake the view is the lake's own scatter colour too: turquoise as made, brown when it says so.
JAGE_TEST(under, a_lakes_scatter_colour_fills_the_view_inside) {
    Rig g;
    if (!rig(g, "Unlit", {0.02f, 0.02f, 0.02f, 1}, true)) return;
    if (g.slots()) return;
    wa::Water& water = *g.w.get<wa::Water>(g.body);
    water.clarity = 1.5f;
    water.deep_color = {0, 0, 0, 1};
    look(g, {0, -2, 0}, 0);
    for (const Tier tier : kTiers) {
        Picture px;
        water.scatter_color = wa::Water{}.scatter_color;
        JAGE_CHECK(draw(g, tier, px, 6));
        const Mean made = mean(px, 0, 0, kW, kH);
        water.scatter_color = {0.10f, 0.05f, 0.02f, 1};
        JAGE_CHECK(draw(g, tier, px, 6));
        const Mean brown = mean(px, 0, 0, kW, kH);
        std::printf("    %s: %.4f %.4f %.4f as made, %.4f %.4f %.4f in brown\n", kTierName[static_cast<std::size_t>(tier)], made.r, made.g, made.b, brown.r, brown.g, brown.b);
        // the water dims each channel by its own share, the same for every colour
        const jage::schema::Color own = wa::Water{}.scatter_color, now = water.scatter_color;
        const auto scales = [](double with_own, float own_c, double with_now, float now_c) { const double was = with_now * static_cast<double>(own_c), is = with_own * static_cast<double>(now_c); return std::fabs(is - was) < 0.05 * is; };
        JAGE_CHECK(made.g > 2 * made.r && made.b > 2 * made.r && brown.r > brown.g && brown.g > brown.b);
        JAGE_CHECK(scales(made.r, own.r, brown.r, now.r) && scales(made.g, own.g, brown.g, now.g) && scales(made.b, own.b, brown.b, now.b));
    }
}

// Where two bodies meet, the camera's and its neighbour's surface are one ceiling: over the seam the picture is as bright as before it
JAGE_TEST(under, a_neighbours_surface_is_seen_from_below) {
    for (const bool sea : {false, true}) {
        Rig g;
        if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1}, true)) return;
        if (g.slots()) return;
        wa::Water& lake = *g.w.get<wa::Water>(g.body);
        lake.clarity = 20;
        g.w.get<Transform>(g.body)->position.z = 36;  // it ends 4 m ahead of the camera
        if (sea) {
            const e::Entity o = g.w.create<Transform, wa::Ocean>();
            wa::Ocean& oc = *g.w.get<wa::Ocean>(o);
            oc.preset = wa::OceanPreset::Calm;
            oc.weather = wa::WeatherLink::Manual;
            oc.foam = 0;
            oc.clarity = 20;
            g.w.get<Transform>(o)->position.y = -0.05f;
        } else {
            const e::Entity other = g.w.create<Transform, wa::Water>();
            *g.w.get<wa::Water>(other) = *g.w.get<wa::Water>(g.body);
            g.w.get<Transform>(other)->position = {0, kFloor / 2, -44};
        }
        for (const Tier tier : kTiers) {
            look(g, {0, -2, 0}, 30);
            Picture px;
            if (!draw(g, tier, px, 6)) { JAGE_CHECK(false); return; }
            // the seam lies 27 degrees up, over the middle row: the lake's own water above it in the picture, the neighbour's below
            const double own = mean(px, 0, 0, kW, kH / 3).luma(), next = mean(px, 0, kH / 2 + 8, kW, kH * 3 / 4).luma();
            std::printf("    %s, %s: %.4f in its own surface, %.4f in the neighbour's\n", sea ? "lake and sea" : "lake and lake", kTierName[static_cast<int>(tier)], own, next);
            JAGE_CHECK(next > 0.55 * own);
        }
    }
}

// A pool 2 m below the one the camera is in shows its upper side, and the camera's water lies before it
JAGE_TEST(under, a_lower_pool_is_seen_from_above) {
    for (const Tier tier : kTiers) {
        Picture bare_water;
        for (const bool with : {false, true}) {
            Rig g;
            if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1}, true)) return;
            if (g.slots()) return;
            g.w.get<wa::Water>(g.body)->clarity = 1;
            g.w.get<Transform>(g.body)->position.z = 36;  // it ends 4 m ahead of the camera
            if (with) {
                const e::Entity lower = g.w.create<Transform, wa::Water>();
                *g.w.get<wa::Water>(lower) = *g.w.get<wa::Water>(g.body);
                g.w.get<wa::Water>(lower)->size = {80, 2.5f, 80};
                g.w.get<Transform>(lower)->position = {0, -3.75f, -44};
            }
            look(g, {0, -1.5f, 0}, 0);
            Picture px;
            if (!draw(g, tier, px, 6)) { JAGE_CHECK(false); return; }
            if (!with) { bare_water = px; continue; }
            std::vector<float> front;
            std::uint32_t w = 0, h = 0;
            if (!wa::read_front_depth(*g.r, front, w, h, true)) { JAGE_CHECK(false); return; }
            std::uint32_t above = 0, below = 0, far = 0;
            int off = 0;
            for (std::uint32_t y = h / 2; y < h; ++y)
                for (std::uint32_t x = 0; x < w; ++x) {
                    const float f = front[std::size_t{y} * w + x];
                    if (std::fabs(f) > 1e29f) continue;
                    ++(f > 0 ? above : below);
                    const std::size_t i = (std::size_t{y} * w + x) * 4;
                    if (std::fabs(f) <= 12) continue;
                    ++far;
                    for (std::size_t c = 0; c < 3; ++c) off = std::max(off, std::abs(static_cast<int>(px[i + c]) - static_cast<int>(bare_water[i + c])));
                }
            std::printf("    %s: %u pixels see the lower pool from above, %u from below; past 12 m %d of 255 from the water alone\n", kTierName[static_cast<int>(tier)], above, below, off);
            JAGE_CHECK(above > 2000 && below == 0 && far > 500 && off <= 8);
        }
    }
}

// A probe captured while the main camera is under water holds what one captured from the air holds
JAGE_TEST(under, a_probes_capture_is_not_in_the_cameras_water) {
    Rig g;
    if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1})) return;
    if (g.slots()) return;
    g.w.get<wa::Ocean>(g.body)->clarity = 1;
    rn::RuntimeMaterial m("Lit");
    (void)m.set_color("_BaseColor", {0.8f, 0.8f, 0.05f, 0.9f});
    (void)m.set_float("_Surface", 1);
    g.materials.push_back(g.r->create_material("under-probe-blend", m));
    JAGE_CHECK(quad(g, {-15, 5, -10}, {30, 0, 0}, {0, 20, 0}, g.materials.back()));
    const e::Entity probe = g.w.create<Transform, rn::ReflectionProbe>();
    g.w.get<Transform>(probe)->position = {0, 10, 0};
    rn::ReflectionProbe& pr = *g.w.get<rn::ReflectionProbe>(probe);
    pr.type = rn::ReflectionProbeType::Baked;
    pr.resolution = 16;
    pr.box_size = {60, 60, 60};
    jage::assets::Image faces[2];
    for (const bool under : {false, true}) {
        look(g, {0, under ? -2.0f : 3.0f, 0}, 0);
        Picture px;
        std::string error;
        JAGE_CHECK(draw(g, Tier::High, px, 6));
        JAGE_CHECK((wa::render_stats(*g.r).lens == rn::WaterLens::Under) == under);
        JAGE_CHECK(g.r->capture_reflection_probe(g.w, settings(Tier::High), probe.id(), faces[under ? 1 : 0], error));
    }
    std::size_t other = 0;
    if (faces[0].pixels.size() == faces[1].pixels.size()) for (std::size_t i = 0; i < faces[0].pixels.size(); ++i) other += faces[0].pixels[i] != faces[1].pixels[i] ? 1u : 0u;
    std::printf("    %zu of %zu bytes differ\n", other, faces[0].pixels.size());
    JAGE_CHECK(!faces[0].pixels.empty() && faces[0].pixels.size() == faces[1].pixels.size() && other == 0);
}

// A blended quad 30 m off in water of 1 m clarity is the water's colour, whatever its material
JAGE_TEST(under, every_blended_material_takes_the_waters_fog) {
    for (const char* kind : {"Lit", "Unlit", "BakedLit", "Skin"}) {
        const bool skin = std::string_view(kind) == "Skin";
        const char* shader = skin ? "Lit" : kind;
        Picture bare_water;
        for (const bool with : {false, true}) {
            Rig g;
            if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1})) return;
            if (g.slots()) return;
            g.w.get<wa::Ocean>(g.body)->clarity = 1;
            if (with) {
                rn::RuntimeMaterial m(shader);
                (void)m.set_color("_BaseColor", {0.8f, 0.8f, 0.05f, 0.9f});
                (void)m.set_float("_Surface", 1);
                if (skin) (void)m.set_float("_Skin", 1);
                g.materials.push_back(g.r->create_material("under-blend", m));
                JAGE_CHECK(quad(g, {-15, -5, -30}, {30, 0, 0}, {0, 5, 0}, g.materials.back()));
            }
            look(g, {0, -2.5f, 0}, 0);
            Picture px;
            if (!draw(g, Tier::High, px, 6)) { JAGE_CHECK(false); return; }
            if (!with) { bare_water = px; continue; }
            const std::size_t i = (std::size_t{kW} * (kH / 2) + kW / 2) * 4;
            int off = 0;
            for (std::size_t c = 0; c < 3; ++c) off = std::max(off, std::abs(static_cast<int>(px[i + c]) - static_cast<int>(bare_water[i + c])));
            std::printf("    %s: %d of 255 from the water alone\n", kind, off);
            JAGE_CHECK(off <= 8);
        }
    }
}

// A river's sides do not depend on which way its profile is written
JAGE_TEST(under, a_river_has_one_upper_side_either_way_round) {
    for (const float way : {1.0f, -1.0f}) {
        Rig g;
        if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1}, true)) return;
        if (g.slots()) return;
        jage::spline::link_spline_components();
        g.w.destroy(g.body);
        g.body = g.w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
        jage::spline::Spline& s = *g.w.get<jage::spline::Spline>(g.body);
        s.points.clear();
        for (const Vec3 p : {Vec3{0, 0, 60}, Vec3{0, 0, 0}, Vec3{0, 0, -60}}) s.points.push_back(p);
        jage::spline::SplineSweep& sweep = *g.w.get<jage::spline::SplineSweep>(g.body);
        sweep.profile.clear();
        sweep.profile.push_back(jage::schema::Vec2{-20 * way, 0});
        sweep.profile.push_back(jage::schema::Vec2{20 * way, 0});
        g.w.get<wa::Water>(g.body)->kind = wa::WaterKind::River;
        g.w.get<wa::Water>(g.body)->depth = -kFloor;
        for (const float y : {0.12f, -0.12f}) {
            look(g, {0, y, 0}, y > 0 ? -5.0f : 5.0f);
            Picture px;
            std::vector<float> depth;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(draw(g, Tier::High, px, 6) && wa::render_stats(*g.r).lens == rn::WaterLens::AtSurface && wa::read_front_depth(*g.r, depth, w, h, true));
            std::size_t above = 0, below = 0;
            for (const float d : depth) { above += d > 0 && d < 1e29f ? 1u : 0u; below += d < 0 ? 1u : 0u; }
            std::printf("    profile towards %+.0f x, at %.2f m: %zu pixels from above, %zu from below\n", static_cast<double>(way), static_cast<double>(y), above, below);
            JAGE_CHECK(y > 0 ? above > 100 && below == 0 : below > 100 && above == 0);
        }
        look(g, {0, -1, -500}, -5);
        Picture far_view;
        JAGE_CHECK(draw(g, Tier::High, far_view, 6) && wa::render_stats(*g.r).lens == rn::WaterLens::Air);
        jage::spline::release(g.w);
    }
}

// Under a lake's floor there is no water: a tunnel 1 m below it is in the air
JAGE_TEST(under, a_tunnel_below_a_lake_is_dry) {
    Rig g;
    if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1}, true)) return;
    if (g.slots()) return;
    JAGE_CHECK(warm(g));
    Picture px;
    for (const float y : {kFloor + 0.5f, kFloor - 1.0f}) {
        look(g, {0, y, 0}, 0);
        JAGE_CHECK(draw(g, Tier::High, px, 4));
        const rn::WaterLens lens = wa::render_stats(*g.r).lens;
        std::printf("    %.1f m from the lake's floor: lens %d\n", static_cast<double>(y - kFloor), static_cast<int>(lens));
        JAGE_CHECK(lens == (y > kFloor ? rn::WaterLens::Under : rn::WaterLens::Air));
    }
}

// The line across the lens bends the water, never the bed without it: over a red bed in turbid water nothing red shows
JAGE_TEST(under, the_line_shows_no_bare_bed) {
    Rig g;
    if (!rig(g, "Unlit", {0.9f, 0.02f, 0.02f, 1})) return;
    if (g.slots()) return;
    g.w.get<wa::Ocean>(g.body)->clarity = 0.5f;
    JAGE_CHECK(warm(g));
    for (const Tier tier : kTiers) {
        std::size_t red = 0;
        for (int k = -6; k <= 6; ++k) {
            look(g, {0, 0.02f * static_cast<float>(k), 0}, 0);
            Picture px;
            if (!draw(g, tier, px, 2)) { JAGE_CHECK(false); return; }
            for (std::size_t i = 0; i < px.size(); i += 4) red += linear(px[i]) > linear(px[i + 1]) + 0.02 ? 1u : 0u;
        }
        std::printf("    %s: %zu red pixels along the line\n", kTierName[static_cast<int>(tier)], red);
        JAGE_CHECK(red == 0);
    }
}

// Under a storm's crests at MSAA 4 no pixel at a wave's rim, where the front depth breaks, stands out dark between those over and under it
JAGE_TEST(under, a_storm_from_below_shows_no_dashes) {
    Rig g;
    if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1})) return;
    if (g.slots()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.preset = wa::OceanPreset::Storm;
    o.clarity = 6;
    JAGE_CHECK(warm(g));
    for (const Tier tier : kTiers) {
        std::size_t dashes = 0, frames = 0;
        double deepest = 0;
        for (int k = 0; k < 40; ++k) {
            look(g, {7.0f * static_cast<float>(k), -4 + 0.2f * static_cast<float>(k), 0}, 0);
            Picture px;
            if (!draw(g, tier, px, 2, 4)) { JAGE_CHECK(false); return; }
            if (wa::render_stats(*g.r).lens == rn::WaterLens::Air) continue;
            ++frames;
            std::vector<float> front;
            std::uint32_t fw = 0, fh = 0;
            if (!wa::read_front_depth(*g.r, front, fw, fh)) { JAGE_CHECK(false); return; }
            const auto at = [&](std::uint32_t x, std::uint32_t y) { return front[std::size_t{y} * fw + x]; };
            const auto luma = [&](std::uint32_t x, std::uint32_t y) { const std::size_t i = (std::size_t{y} * kW + x) * 4; return 0.2 * px[i] + 0.7 * px[i + 1] + 0.1 * px[i + 2]; };
            for (std::uint32_t y = 2; y + 2 < kH; ++y)
                for (std::uint32_t x = 0; x < kW; ++x) {
                    const double up = luma(x, y - 1), down = luma(x, y + 1);
                    const float near = std::min({at(x, y - 1), at(x, y), at(x, y + 1)}), far = std::max({at(x, y - 1), at(x, y), at(x, y + 1)});
                    const double darker = std::min(up, down) - luma(x, y);
                    if (far > 2 * near && std::fabs(up - down) < 6 && darker > 6) { ++dashes; deepest = std::max(deepest, darker); }
                }
        }
        std::printf("    %s: %zu dark pixels in %zu frames, the darkest by %.1f of 255\n", kTierName[static_cast<int>(tier)], dashes, frames, deepest);
        JAGE_CHECK(dashes <= 3);  // a dashed line is 27 and more, one lone pixel is lavapipe's coverage
    }
}

// Foam on the surface seen from below lets the cells' light through as it does the sky's
JAGE_TEST(under, foam_from_below_takes_the_cell_bounce) {
    Rig g;
    if (!rig(g, "Unlit", {0, 0, 0, 1})) return;
    if (g.slots() || !rn::feature_refusal(g.dev->capabilities(), "gi.bounce").empty()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.preset = wa::OceanPreset::Storm;
    o.foam = 2;
    o.clarity = 20;
    rn::RuntimeMaterial glow("Lit");
    (void)glow.set_color("_EmissionColor", {40, 0, 0, 1});
    g.materials.push_back(g.r->create_material("under-glow", glow));
    // a cell holds light within four voxels of a surface: at the third level's 1 m, 4 m over the sea
    if (!quad(g, {-10, 4, -15}, {20, 0, 0}, {0, 0, 20}, g.materials.back())) { JAGE_CHECK(false); return; }
    JAGE_CHECK(warm(g));
    look(g, {0, -5, 0}, 50);
    for (const Tier tier : {Tier::Low, Tier::High}) {
        rn::RenderSettings s = settings(tier);
        s.dynamic_gi = true;
        s.scene_clipmap = rn::SceneClipmapTier::Low;
        std::vector<float> px[2];
        for (unsigned k = 0; k < 2; ++k) {
            s.gi_bounce = k == 0 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
            std::uint32_t frames = 0;
            std::string error;
            JAGE_CHECK(rn::settle_clipmap(*g.r, g.w, s, 1800, frames, error) && g.r->render_to_float(g.w, s, px[k], error));
        }
        // the glowing panel stands in the window in both pictures and moves by one step of its half floats, 1/64
        std::size_t grown = 0, sunk = 0;
        double most = 0;
        for (std::size_t i = 0; i < px[0].size() && px[1].size() == px[0].size(); i += 4) {
            const double d = static_cast<double>(px[1][i]) - static_cast<double>(px[0][i]);
            most = std::max(most, d);
            if (d > 0.02) ++grown;
            if (d < -0.02) ++sunk;
        }
        std::printf("    %s: %zu pixels redder by up to %.4f, %zu less\n", kTierName[static_cast<int>(tier)], grown, most, sunk);
        JAGE_CHECK(grown > 40 && most > 0.1 && sunk == 0);
    }
}

// Two cameras in the water whose pipelines differ in the samples, the temporal method or the target's range: while the worker makes the
// second one's, both keep the view and the first its settings
JAGE_TEST(under, cameras_of_other_targets_keep_the_view) {
    for (const char* other : {"samples", "temporal", "range"}) {
        Rig g;
        if (!rig(g, "Unlit", {0.3f, 0.3f, 0.3f, 1})) return;
        if (g.slots()) return;
        JAGE_CHECK(warm(g));
        look(g, {0, -2, 0}, 0);
        Picture px;
        JAGE_CHECK(draw(g, Tier::High, px, 6));
        JAGE_CHECK(wa::render_stats(*g.r).lens == rn::WaterLens::Under);
        rn::RenderSettings second = settings(Tier::High, std::string_view(other) == "samples" ? 4 : 1);
        if (std::string_view(other) == "temporal") second.aa_method = rn::AaMethod::Temporal;
        if (std::string_view(other) == "range") second.scene_hdr = false;
        g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        g.r->set_settings_wait(600000000000);  // past the deadline below: a slow machine is no fall back
        std::uint32_t fell = 0, waited = 0;
        int frames = 0;
        bool seen = false;
        std::string error;
        // until the second camera has waited for its pipelines and then sees its view in its own settings: the temporal method starts with programs of its own
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && !(waited > 0 && seen); ++frames) {
            std::uint32_t before = wa::render_stats(*g.r).early_frames;
            JAGE_CHECK(g.r->render_to_image(g.w, second, px, error));
            const bool holds = g.r->stats().held_settings;
            waited += wa::render_stats(*g.r).early_frames - before + (holds ? 1u : 0u);
            seen = !holds && wa::render_stats(*g.r).lens == rn::WaterLens::Under;
            before = wa::render_stats(*g.r).early_frames;
            JAGE_CHECK(draw(g, Tier::High, px, 1));
            fell += wa::render_stats(*g.r).early_frames - before + (g.r->stats().held_settings ? 1u : 0u);
            (void)g.r->step_threaded_pipelines();
        }
        g.r->set_threaded_pipelines(false);
        std::printf("    other %s: the second camera waited %u of %d frames, the first fell back in %u\n", other, waited, frames, fell);
        JAGE_CHECK(waited > 0 && seen && fell == 0);
        for (int k = 0; k < 6; ++k) JAGE_CHECK(g.r->render_to_image(g.w, second, px, error));
        JAGE_CHECK(wa::render_stats(*g.r).lens == rn::WaterLens::Under);  // made, the second one has its view too
    }
}

// Acceptance: the pictures of each case on every backend: caustics from above, the line across the lens, the view under water, the window, a
// dry volume. Metal's file; Metal within four levels in one byte in 200, Vulkan the same, D3D12 within eight levels in one byte in 50.
JAGE_TEST(under, the_pictures_of_each_case) {
    Rig g;
    if (!rig(g, "Lit", {0.6f, 0.55f, 0.45f, 1})) return;
    if (g.slots()) return;
    wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
    o.caustics = 0.8f;
    o.clarity = 12;
    (void)quad(g, {-6, kFloor, -9}, {4, 0, 0}, {0, 7, 0}, material(g, "Lit", {0.7f, 0.3f, 0.15f, 1}));
    struct Case { const char* name; Vec3 at; float pitch; bool dry; };
    const Case cases[] = {{"above", {0, 2.5f, 0}, -35, false}, {"line", {0, 0.05f, 0}, -4, false}, {"under", {0, -2.5f, 0}, 0, false}, {"window", {0, -3, 0}, 60, false}, {"dry", {0, -3, 0}, -10, true}};
    Picture sheet;
    for (const Case& c : cases) {
        e::Entity box;
        if (c.dry) {
            box = g.w.create<Transform, wa::WaterExcluder>();
            g.w.get<Transform>(box)->position = {0, -4, 0};
            g.w.get<wa::WaterExcluder>(box)->size = {10, 4, 10};
        }
        look(g, c.at, c.pitch);
        Picture px;
        if (!draw(g, Tier::High, px, 2)) { JAGE_CHECK(false); return; }
        sheet.insert(sheet.end(), px.begin(), px.end());
        if (c.dry) g.w.destroy(box);
    }
    const jage::rhi::Backend backend = g.dev->capabilities().backend;
    const bool metal = backend == jage::rhi::Backend::Metal, d3d = backend == jage::rhi::Backend::D3D12;
    const std::string file = std::string(JAGE_WATER_REFS) + "/underwater.rgba";
    Picture ref;
    if (!jage::test::load_reference(file, sheet, ref, metal)) return;
    const int bound = d3d ? 8 : 4;
    const std::size_t diff = jage::rhi::compare_reference(sheet, ref, bound), limit = sheet.size() / (d3d ? 50u : 200u);
    std::printf("    %zu bytes beyond %d levels (at most %zu)\n", diff, bound, limit);
    if (diff > limit) jage::test::keep_actual(file, sheet);
    JAGE_CHECK(diff <= limit);
}

namespace {
// bars on the floor and a red board that swims to the left while the camera strafes to the right
struct Swim {
    e::Entity board;
    Vec3 eye;
    float pitch = 0;
};
bool swim_scene(Rig& g, Swim& swim) {
    if (!rig(g, "Unlit", {0.25f, 0.25f, 0.2f, 1})) return false;
    g.w.get<wa::Ocean>(g.body)->clarity = 20;
    const std::uint64_t bar = material(g, "Unlit", {0.8f, 0.8f, 0.7f, 1});
    for (int k = -14; k <= 14; ++k) if (!quad(g, {0.7f * static_cast<float>(k), kFloor + 0.01f, 0}, {0.2f, 0, 0}, {0.6f, 0, -14}, bar)) return false;
    if (!quad(g, {-0.5f, -0.5f, 0}, {1, 0, 0}, {0, 1, 0}, material(g, "Unlit", {0.9f, 0.1f, 0.05f, 1}))) return false;
    swim.board = g.w.create<Transform, rn::MeshRenderer>();
    *g.w.get<rn::MeshRenderer>(swim.board) = rn::MeshRenderer{};
    g.w.get<rn::MeshRenderer>(swim.board)->mesh.id = rn::Renderer::submesh_id(g.meshes.back(), 0);
    g.w.get<rn::MeshRenderer>(swim.board)->material.id = g.materials.back();
    return true;
}
void swim_to(Rig& g, const Swim& swim, int frame) {
    const auto k = static_cast<float>(frame);
    look(g, {swim.eye.x + 0.04f * k, swim.eye.y, swim.eye.z}, swim.pitch);
    g.w.get<Transform>(swim.board)->position = {2.6f - 0.03f * k, swim.eye.y > 0 ? 0.9f : -2.6f, -5};
}
rn::RenderSettings swim_settings(int frame, rn::AaMethod method, rn::AaTemporalQuality quality) {
    rn::RenderSettings s = settings(Tier::High);
    s.time_seconds = 12 + frame / 60.0;
    s.aa_method = method;
    s.aa_temporal_quality = quality;
    s.aa_sharpness = 0;
    return s;
}
}  // namespace

// Under the temporal method the water between a camera in it and the ground leaves the ground's own motion in the target (manual 15 and 37)
JAGE_TEST(under, the_medium_keeps_the_motion_of_what_it_covers) {
    std::vector<float> motion[2], reactive[2];
    for (int dry = 0; dry < 2; ++dry) {
        Rig g;
        Swim swim;
        swim.eye = {0, -2, 0};
        swim.pitch = -50;
        if (!swim_scene(g, swim)) return;
        if (g.slots() || !rn::temporal_capable(g.dev->capabilities())) return;
        if (dry != 0) g.w.destroy(g.body);
        else JAGE_CHECK(warm(g));
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        rn::test::VelocityReader* velocity = reader.get();
        g.r->add_feature(std::move(reader));
        for (int k = 0; k < 6; ++k) {
            swim_to(g, swim, k);
            Picture px;
            std::string error;
            JAGE_CHECK(g.r->render_to_image(g.w, swim_settings(k, rn::AaMethod::Temporal, rn::AaTemporalQuality::High), px, error));
        }
        if (dry == 0) JAGE_CHECK(wa::render_stats(*g.r).lens == rn::WaterLens::Under);
        motion[dry] = velocity->pixels();
        reactive[dry] = velocity->reactive();
    }
    JAGE_CHECK(motion[0].size() == std::size_t{kW} * kH * 2 && motion[1].size() == motion[0].size() && reactive[0].size() == std::size_t{kW} * kH);
    if (motion[0].size() != motion[1].size() || reactive[0].size() != std::size_t{kW} * kH) return;
    double apart_most = 0, moved = 0, covered = 0;
    std::size_t off = 0;
    for (std::size_t i = 0; i < reactive[0].size(); ++i) {
        const double dx = static_cast<double>(motion[0][i * 2] - motion[1][i * 2]), dy = static_cast<double>(motion[0][i * 2 + 1] - motion[1][i * 2 + 1]), d = std::sqrt(dx * dx + dy * dy);
        apart_most = std::max(apart_most, d);
        off += d > 0.01 ? 1u : 0u;
        moved = std::max(moved, static_cast<double>(std::fabs(motion[1][i * 2])));
        covered = std::max(covered, static_cast<double>(reactive[0][i]));
    }
    std::printf("    the ground moves by up to %.2f pixels a frame; under water %zu pixels off, at most %.4f, reactive at most %.3f\n", moved, off, apart_most, covered);
    JAGE_CHECK(moved > 1 && off == 0 && covered == 0);
}

JAGE_TEST(under, clear_water_keeps_the_motion_of_a_swimming_board) {
    constexpr int frames = 16;
    constexpr std::size_t count = std::size_t{kW} * kH;
    for (float strafe : {0.0f, 0.04f}) {
        std::vector<float> dry, wet, reactive, resolved, plain;
        std::vector<double> truth(count * 4);
        for (int pass = 0; pass < 3; ++pass) {
            Rig g;
            Swim swim;
            if (!swim_scene(g, swim)) return;
            if (g.slots() || !rn::temporal_capable(g.dev->capabilities())) return;
            if (!warm(g)) { JAGE_CHECK(false); return; }
            if (pass == 0) g.w.destroy(g.body);
            auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
            auto* velocity = reader.get();
            if (pass != 2) g.r->add_feature(std::move(reader));
            const auto method = pass == 2 ? rn::AaMethod::None : rn::AaMethod::Temporal;
            std::string error;
            std::vector<float> picture;
            for (int k = 0; k < frames; ++k) {
                const float f = static_cast<float>(k + 1 - frames);
                look(g, {strafe * f, 1.6f, 0}, -30);
                g.w.get<Transform>(swim.board)->position = {-0.12f * f, -1.3f, -5};
                g.w.advance_tick();
                const auto s = swim_settings(k, method, rn::AaTemporalQuality::High);
                if (!g.r->render_to_float(g.w, s, picture, error)) { JAGE_CHECK(false); return; }
            }
            if (pass == 0) dry = velocity->pixels();
            else if (pass == 1) {
                wet = velocity->pixels();
                reactive = velocity->reactive();
                resolved = picture;
            } else {
                plain = picture;
                auto s = swim_settings(frames - 1, method, rn::AaTemporalQuality::High);
                s.reference_offset = true;
                for (int j = 0; j < 16; ++j) {
                    s.reference_offset_pixels[0] = (static_cast<float>(j % 4) + 0.5f) * 0.25f - 0.5f;
                    s.reference_offset_pixels[1] = (static_cast<float>(j / 4) + 0.5f) * 0.25f - 0.5f;
                    if (!g.r->render_to_float(g.w, s, picture, error) || picture.size() != truth.size()) { JAGE_CHECK(false); return; }
                    for (std::size_t i = 0; i < truth.size(); ++i) truth[i] += static_cast<double>(picture[i]) / 16;
                }
            }
        }
        if (dry.size() != 2 * count || wet.size() != dry.size() || reactive.size() != count ||
            resolved.size() != truth.size() || plain.size() != truth.size()) { JAGE_CHECK(false); return; }
        std::size_t board = 0, edge = 0;
        double apart = 0, taa_error = 0, plain_error = 0;
        for (std::size_t i = 1; i + 1 < count; ++i) {
            const auto swimmer = [&](std::size_t at) { return std::fabs(dry[at * 2]) > 2.0f; };
            if (swimmer(i) && std::fabs(reactive[i] - 0.25f) < 0.001f) {
                for (std::size_t c = 0; c < 2; ++c)
                    apart = std::max(apart, std::fabs(static_cast<double>(wet[i * 2 + c] - dry[i * 2 + c])));
                ++board;
            }
            if (swimmer(i - 1) == swimmer(i + 1)) continue;
            for (std::size_t c = 0; c < 3; ++c) {
                const auto k = i * 4 + c;
                const double reference = rn::aa_level(truth[k]);
                taa_error += std::fabs(rn::aa_level(static_cast<double>(resolved[k])) - reference);
                plain_error += std::fabs(rn::aa_level(static_cast<double>(plain[k])) - reference);
                ++edge;
            }
        }
        const double n = static_cast<double>(std::max<std::size_t>(edge, 1));
        std::printf("    board, camera %.2f m/frame, %zu pixels, motion delta %.4f px, edge vs 16 offsets: plain %.3f, temporal %.3f levels\n",
                    static_cast<double>(strafe), board, apart, plain_error / n, taa_error / n);
        // the calm sea's waves bend the view of the board by up to 0.05 pixels a frame, and its motion follows them
        JAGE_CHECK(board > 150 && apart < 0.1);
        JAGE_CHECK(edge > 120 && taa_error / n <= plain_error / n + 5.0);
    }
}

// Bug: with gi.bounce every form of the water counted as the view inside it, and clear water no longer kept the motion of what is seen through it
JAGE_TEST(under, clear_water_keeps_the_motion_under_it_with_the_cell_bounce) {
    constexpr int frames = 4;
    constexpr std::size_t count = std::size_t{kW} * kH;
    std::vector<float> motion[2], reactive;
    for (int wet = 0; wet < 2; ++wet) {
        Rig g;
        Swim swim;
        if (!swim_scene(g, swim)) return;
        if (g.slots() || !rn::temporal_capable(g.dev->capabilities()) || !rn::feature_refusal(g.dev->capabilities(), "gi.bounce").empty()) return;
        if (!warm(g)) { JAGE_CHECK(false); return; }
        if (wet == 0) g.w.destroy(g.body);
        auto reader = std::make_unique<rn::test::VelocityReader>(*g.dev);
        auto* velocity = reader.get();
        g.r->add_feature(std::move(reader));
        std::string error;
        std::vector<float> picture;
        for (int k = 0; k < frames; ++k) {
            const float f = static_cast<float>(k + 1 - frames);
            look(g, {0, 1.6f, 0}, -30);
            g.w.get<Transform>(swim.board)->position = {-0.12f * f, -1.3f, -5};
            g.w.advance_tick();
            auto s = swim_settings(k, rn::AaMethod::Temporal, rn::AaTemporalQuality::High);
            s.dynamic_gi = true;
            s.scene_clipmap = rn::SceneClipmapTier::Low;
            s.gi_bounce = rn::GiBounce::Pixel;
            if (!g.r->render_to_float(g.w, s, picture, error)) { JAGE_CHECK(false); return; }
        }
        motion[wet] = velocity->pixels();
        if (wet == 1) reactive = velocity->reactive();
    }
    if (motion[0].size() != 2 * count || motion[1].size() != 2 * count || reactive.size() != count) { JAGE_CHECK(false); return; }
    std::size_t board = 0;
    double apart = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (std::fabs(motion[0][i * 2]) <= 2.0f || std::fabs(reactive[i] - 0.25f) >= 0.001f) continue;
        for (std::size_t c = 0; c < 2; ++c) apart = std::max(apart, std::fabs(static_cast<double>(motion[1][i * 2 + c] - motion[0][i * 2 + c])));
        ++board;
    }
    std::printf("    board under water with the cell bounce: %zu pixels, motion delta %.4f px\n", board, apart);
    JAGE_CHECK(board > 150 && apart < 0.1);
}

// A strafing camera and a moving board seen through the water from below, from above and across its line: the method's distance to the
// truth over the picture (`most`) and where it turned (`trail`), as a share of the distance without it
JAGE_TEST(under, temporal_pictures_of_the_water_leave_no_trail) {
    struct Case { const char* name; Vec3 eye; float pitch; double most, trail; };
    const Case cases[] = {{"under water, down", {0, -2, 0}, -35, 1.25, 0.85}, {"under water, up", {0, -3.5f, 0}, 25, 1.75, 1.25}, {"over water, down", {0, 1.6f, 0}, -30, 1.05, 1.05}, {"across the line", {0, 0.02f, 0}, -4, 1.55, 1.15}};
    constexpr int kFirst = 33, kLast = 40;
    for (const Case& c : cases) {
        std::vector<std::vector<float>> truth, frames[3];
        for (int run = 0; run < 3; ++run) {
            Rig g;
            Swim swim;
            swim.eye = c.eye;
            swim.pitch = c.pitch;
            if (!swim_scene(g, swim)) return;
            if (g.slots() || !rn::temporal_capable(g.dev->capabilities())) return;
            JAGE_CHECK(warm(g));
            std::string error;
            std::vector<float> px;
            for (int k = 0; k <= kLast; ++k) {
                swim_to(g, swim, k);
                rn::RenderSettings s = swim_settings(k, run == 0 ? rn::AaMethod::None : rn::AaMethod::Temporal, run == 2 ? rn::AaTemporalQuality::Low : rn::AaTemporalQuality::High);
                if (!g.r->render_to_float(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); JAGE_CHECK(false); return; }
                if (k < kFirst - 4) continue;
                frames[run].push_back(px);
                if (run != 0) continue;
                std::vector<double> sum(px.size(), 0.0);
                s.reference_offset = true;
                for (int o = 0; o < 16; ++o) {
                    s.reference_offset_pixels[0] = (static_cast<float>(o % 4) + 0.5f) * 0.25f - 0.5f;
                    s.reference_offset_pixels[1] = (static_cast<float>(o / 4) + 0.5f) * 0.25f - 0.5f;
                    if (!g.r->render_to_float(g.w, s, px, error) || px.size() != sum.size()) { JAGE_CHECK(false); return; }
                    for (std::size_t i = 0; i < sum.size(); ++i) sum[i] += static_cast<double>(px[i]) / 16;
                }
                std::vector<float>& exact = truth.emplace_back(sum.size());
                for (std::size_t i = 0; i < sum.size(); ++i) exact[i] = static_cast<float>(sum[i]);
            }
        }
        // every pixel, and those the board or an edge left within the last four frames
        double all[3] = {0, 0, 0}, left[3] = {0, 0, 0};
        std::size_t pixels = 0, leaving = 0;
        for (std::size_t f = 4; f < truth.size(); ++f)
            for (std::size_t i = 0; i < truth[f].size(); i += 4) {
                const auto level = [&](const std::vector<float>& px, std::size_t ch) { return rn::aa_level(static_cast<double>(px[i + ch])); };
                double e[3] = {0, 0, 0}, turned = 0;
                for (std::size_t ch = 0; ch < 3; ++ch) {
                    const double t = level(truth[f], ch);
                    turned = std::max(turned, std::fabs(t - level(truth[f - 4], ch)));
                    for (std::size_t run = 0; run < 3; ++run) e[run] += std::fabs(level(frames[run][f], ch) - t) / 3;
                }
                ++pixels;
                leaving += turned > 16 ? 1u : 0u;
                for (std::size_t run = 0; run < 3; ++run) { all[run] += e[run]; left[run] += turned > 16 ? e[run] : 0; }
            }
        const double n = static_cast<double>(pixels), m = static_cast<double>(std::max<std::size_t>(leaving, 1));
        std::printf("    %s: E none %.3f, high %.3f, low %.3f; where the picture turned (%zu pixels) none %.3f, high %.3f, low %.3f\n", c.name, all[0] / n, all[1] / n, all[2] / n, leaving, left[0] / m, left[1] / m, left[2] / m);
        JAGE_CHECK(leaving > 200);
        for (int run = 1; run < 3; ++run) JAGE_CHECK(all[run] <= c.most * all[0] && left[run] <= c.trail * left[0]);
    }
}
