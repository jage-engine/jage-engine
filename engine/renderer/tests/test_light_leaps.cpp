// Light that changes at once, a lamp that goes out and a sun that goes down, in the cells of the scene clipmap (manual 15, "Light that leaps").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/scene_clipmap_scene.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;

namespace {
struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };
struct Tier { rn::SceneClipmapTier tier; const char* name; };
constexpr std::array<Tier, 3> kTiers{{{rn::SceneClipmapTier::Low, "low"}, {rn::SceneClipmapTier::Medium, "medium"}, {rn::SceneClipmapTier::High, "high"}}};
using Point = std::array<double, 3>;

// A corridor 1.6 m wide with a lit room beside it, white walls, a doorway between them and a lamp each, the corridor's first.
constexpr double kHalf = 0.8, kLong = 5, kHigh = 2.6, kWall = 0.16, kRoom = 4.2;
rn::GiSceneDesc corridor() {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> white{0.8, 0.8, 0.8}, wood{0.45, 0.45, 0.45};
    const auto box = [&](const Point& lo, const Point& hi, const std::array<double, 3>& a) { d.boxes.push_back({lo, hi, a}); };
    const double out = kHalf + kWall + kRoom;
    box({-kHalf - 0.3, -0.3, -kLong - 0.3}, {out + 0.3, 0, kLong + 0.3}, wood);
    box({-kHalf - 0.3, kHigh, -kLong - 0.3}, {out + 0.3, kHigh + 0.3, kLong + 0.3}, white);
    box({-kHalf - 0.3, 0, -kLong - 0.3}, {out + 0.3, kHigh, -kLong}, white);
    box({-kHalf - 0.3, 0, kLong}, {out + 0.3, kHigh, kLong + 0.3}, white);
    box({-kHalf - 0.3, 0, -kLong}, {-kHalf, kHigh, kLong}, white);
    box({out, 0, -kLong}, {out + 0.3, kHigh, kLong}, white);
    box({kHalf, 0, -kLong}, {kHalf + kWall, kHigh, 1}, white);
    box({kHalf, 0, 1.9}, {kHalf + kWall, kHigh, kLong}, white);
    box({kHalf, 2, 1}, {kHalf + kWall, kHigh, 1.9}, white);
    d.lights.push_back({{0, 2.3, -1}, 8, 400, {1, 1, 1}});
    d.lights.push_back({{kHalf + kWall + 2.1, 2.3, 0.5}, 8, 400, {1, 1, 1}});
    d.eye = {0, 1.6f, 2.4f}; d.pitch = 0; d.yaw = 180; d.ev100 = 6;  // towards the end whose corners no lamp lights once the corridor's is out
    return d;
}
// a closed room of 5 x 4 m with a nook behind a partition, and one lamp whose rays do not meet the nook's end
rn::GiSceneDesc closed_room() {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> white{0.8, 0.8, 0.8};
    const auto box = [&](const Point& lo, const Point& hi) { d.boxes.push_back({lo, hi, white}); };
    box({-2.8, -0.3, -2.3}, {2.8, 0, 2.3}); box({-2.8, kHigh, -2.3}, {2.8, kHigh + 0.3, 2.3});
    box({-2.8, 0, -2.3}, {2.8, kHigh, -2}); box({-2.8, 0, 2}, {2.8, kHigh, 2.3});
    box({-2.8, 0, -2}, {-2.5, kHigh, 2}); box({2.5, 0, -2}, {2.8, kHigh, 2});
    box({0.6, 0, -2}, {0.6 + kWall, kHigh, 0.8});
    d.lights.push_back({{-1.2, 2.3, -1}, 8, 400, {1, 1, 1}});
    d.eye = {0.68f, 1.6f, 1.9f}; d.pitch = 0; d.yaw = 180; d.ev100 = 6;
    return d;
}
// the most light a level's cells hold in a world box
double brightest_in(const rn::SceneClipmap::Readback& level, const std::vector<std::uint16_t>& light, double cell, const Point& lo, const Point& hi) {
    const std::int32_t n = static_cast<std::int32_t>(level.cells);
    const std::array<std::int32_t, 3> from{level.origin.x / 2, level.origin.y / 2, level.origin.z / 2};
    const auto wrapped = [n](std::int32_t a) { return static_cast<std::size_t>((a % n + n) % n); };
    double most = 0;
    for (std::int32_t z = from[2]; z < from[2] + n; ++z) for (std::int32_t y = from[1]; y < from[1] + n; ++y) for (std::int32_t x = from[0]; x < from[0] + n; ++x) {
        const Point at{(x + 0.5) * cell, (y + 0.5) * cell, (z + 0.5) * cell};
        bool in = true;
        for (std::size_t k = 0; k < 3; ++k) in = in && at[k] > lo[k] && at[k] < hi[k];
        if (in) most = std::max(most, static_cast<double>(rn::clipmap_half_to_double(light[((wrapped(z) * static_cast<std::size_t>(n) + wrapped(y)) * static_cast<std::size_t>(n) + wrapped(x)) * 4 + 1])));
    }
    return most;
}
// a street at noon, and behind a window of 2 x 1.4 m on it a room
rn::GiSceneDesc street() {
    rn::GiSceneDesc d;
    d.kind = rn::GiSceneKind::Bleed;
    const std::array<double, 3> white{0.7, 0.7, 0.7};
    const auto wall = [&](const Point& lo, const Point& hi) { d.boxes.push_back({lo, hi, white}); };
    d.boxes.push_back({{-14, -0.5, -60}, {14, 0, 60}, {0.4, 0.4, 0.4}});
    for (int i = 0; i < 10; ++i) {
        if (i == 4) continue;  // the room's house
        const double z = 58 - 12.0 * i, a = i % 2 != 0 ? 0.6 : 0.45;
        d.boxes.push_back({{5, 0, z - 10}, {13, 8, z}, {a, a, a}});
        d.boxes.push_back({{-13, 0, z - 10}, {-5, 8, z}, {a, a, a}});
    }
    wall({5, 2.6, 0}, {10.5, 2.9, 5.5}); wall({10.2, 0, 0}, {10.5, 2.6, 5.5}); wall({5, 0, 0}, {10.2, 2.6, 0.3}); wall({5, 0, 5.2}, {10.2, 2.6, 5.5});
    wall({5, 0, 0.3}, {5.24, 2.6, 1.8}); wall({5, 0, 3.8}, {5.24, 2.6, 5.2}); wall({5, 0, 1.8}, {5.24, 0.9, 3.8}); wall({5, 2.3, 1.8}, {5.24, 2.6, 3.8});
    wall({-13, 0, 0}, {-5, 8, 10});
    d.sun = true; d.sun_pitch = -40; d.sun_yaw = -80; d.sun_lux = 100000; d.sky = {0.5, 0.5, 0.5};
    d.eye = {9.6f, 1.6f, 2.8f}; d.pitch = 0; d.yaw = 35; d.ev100 = 13;
    return d;
}

// without a card a device that answers as a Mac's, for what the processor plans
std::unique_ptr<jage::rhi::Device> device(bool card) {
    if (card) return jage::test::try_create_native_device("light-leaps", true);
    static std::vector<jage::rhi::DeviceTable> tables;
    std::string error;
    if (tables.empty() && (!jage::rhi::engine_device_tables(jage::rhi::ShaderCode::Metal, tables, error) || tables.empty())) { std::printf("    %s\n", error.c_str()); return nullptr; }
    jage::rhi::DeviceDesc dd;
    dd.prefer_native = false;
    dd.table = &tables.front();
    return jage::rhi::create_device(dd);
}
struct Place {
    static constexpr std::uint32_t kSide = 128;
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::GiScene scene;
    rn::RenderSettings settings;
    std::string error;
    std::uint64_t target = 0;
    std::vector<float> seen;
    bool ok = false;
    Place(bool card, rn::SceneClipmapTier tier, const rn::GiSceneDesc& desc) : dev(device(card)) {
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_gi_scene(*renderer, world, desc, scene, error)) { std::printf("    %s\n", error.c_str()); return; }
        world.get<rn::Camera>(scene.camera)->post_processing = false;
        settings = rn::test_scene_settings();
        settings.width = settings.height = kSide;
        settings.msaa = 1;
        settings.scene_clipmap = tier;
        settings.gi_bounce = rn::GiBounce::Pixel;
        settings.final_gather = rn::FinalGather::Off;
        settings.depth_normals_prepass = false;
        ok = true;
    }
    // a second camera that draws into a texture
    void watch(const jage::schema::Vec3& at, float yaw) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(e)->position = at;
        world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(0, yaw, 0);
        rn::Camera& c = *world.get<rn::Camera>(e);
        c = *world.get_read<rn::Camera>(scene.camera);
        c.main = false;
        target = renderer->create_render_texture("light-leaps/target", kSide, kSide, rn::TextureFormat::RGBAFloat);
        c.target_texture.id = target;
    }
    bool draw() {
        world.advance_tick();
        const bool drawn = renderer->render_to_float(world, settings, seen, error);
        while (jage::jobs::help_once()) {}
        if (!drawn) std::printf("    %s\n", error.c_str());
        return drawn;
    }
    bool settle() {
        std::uint32_t frames = 0;
        if (rn::settle_clipmap(*renderer, world, settings, 6000, frames, error)) return true;
        std::printf("    %s\n", error.c_str());
        return false;
    }
    void lamp(std::size_t i, float share) { world.get<rn::Light>(scene.lights[i])->intensity = scene.desc.lights[i].lumen * share; }
    void night() {
        world.get<rn::Light>(scene.sun)->intensity = 0;
        auto& sky = world.get<rn::Environment>(scene.environment)->ambient_sky_color;
        sky = {sky.r * 0.01f, sky.g * 0.01f, sky.b * 0.01f, sky.a};
    }
    const rn::SceneClipmap& cells() const { return *renderer->scene_clipmap(); }
    // what the frame spent of the walk's bricks: a fade counts as an eighth of one
    double spent() const {
        const rn::ClipmapLightWork work = cells().last_light();
        return static_cast<double>(work.gathered.size()) + static_cast<double>(work.faded.size()) / 8;
    }
};
bool ready(const Place& p, const char* what) {
    if (!jage::test::require_graphics_device(p.dev, what) || rn::refusal_test::skips(*p.dev, "gi.bounce")) return false;
    JAGE_CHECK(p.ok);
    return p.ok;
}
double brick_side(std::uint32_t level) { return rn::scene_clipmap_voxel_size(level) * rn::kClipmapBrick; }
// bricks between one and the nearest of some eyes
std::int32_t bricks_off(const rn::ClipmapLightWork::Brick& b, const std::vector<Point>& eyes) {
    std::int32_t least = std::numeric_limits<std::int32_t>::max();
    for (const Point& e : eyes) {
        const auto at = [&](std::size_t k) { return static_cast<std::int32_t>(std::floor(e[k] / brick_side(b.level))); };
        least = std::min(least, std::max({std::abs(b.at.x - at(0)), std::abs(b.at.y - at(1)), std::abs(b.at.z - at(2))}));
    }
    return least;
}
// metres between a brick and a box
double gap(const rn::ClipmapLightWork::Brick& b, const Point& lo, const Point& hi) {
    const double side = brick_side(b.level);
    const std::array<double, 3> at{b.at.x * side, b.at.y * side, b.at.z * side};
    double most = 0;
    for (std::size_t k = 0; k < 3; ++k) most = std::max({most, at[k] - hi[k], lo[k] - at[k] - side});
    return most;
}
}  // namespace

// Bug: the light a lamp left behind stayed for seconds in the cells its own light reached; the walk came to them as to all the others.
JAGE_TEST(clipmap, a_lamp_that_goes_out_fades_what_it_lit_and_lights_it_first_within_the_budget) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Place p(false, t.tier, corridor());
        JAGE_CHECK(p.ok && p.settle());
        if (!p.ok) return;
        const double budget = rn::scene_clipmap_tier_params(t.tier).light_bricks;
        p.lamp(0, 0);
        std::size_t faded = 0, first = 0, outside = 0, steady = 0;
        double most = 0;
        std::uint32_t ends = 0, lit_after = 0;
        // every brick with some of the corridor's air sees its lamp
        const auto key = [](const rn::ClipmapLightWork::Brick& b) { return std::array<std::int32_t, 3>{b.at.x, b.at.y, b.at.z}; };
        const auto in_corridor = [&](const rn::ClipmapLightWork::Brick& b) { return b.level == 0 && gap(b, {-kHalf + 0.01, 0.01, -kLong + 0.01}, {kHalf - 0.01, kHigh - 0.01, kLong - 0.01}) <= 0; };
        // no ray of the lamp lands beyond the walls, and there a brick fades only where the other lamp's range ends
        const auto beyond = [&](const rn::ClipmapLightWork::Brick& b) { return b.level == 0 && gap(b, {-kHalf, 0, -kLong}, {kHalf + kWall + kRoom, kHigh, kLong}) > 0.01; };
        const auto by_the_other = [&](const rn::ClipmapLightWork::Brick& b) {
            const auto& other = p.scene.desc.lights[1];
            const double side = brick_side(b.level);
            const std::array<double, 3> at{b.at.x * side, b.at.y * side, b.at.z * side};
            double square = 0;
            for (std::size_t k = 0; k < 3; ++k) { const double d = std::max({at[k] - other.position[k], other.position[k] - at[k] - side, 0.0}); square += d * d; }
            return square < other.range * other.range;
        };
        std::set<std::array<std::int32_t, 3>> dimmed, walked;
        for (std::uint32_t f = 1; f <= 60; ++f) {
            JAGE_CHECK(p.draw());
            const rn::ClipmapLightWork work = p.cells().last_light();
            most = std::max(most, p.spent());
            faded += work.faded.size();
            if (!work.faded.empty()) ends = f;
            for (const auto& b : work.faded) if (in_corridor(b.brick)) dimmed.insert(key(b.brick));
            for (const auto& b : work.faded) outside += beyond(b.brick) && by_the_other(b.brick) ? 1 : 0;
            for (const auto& b : work.gathered) {
                steady += b.steady ? 1 : 0;
                if (first < static_cast<std::size_t>(budget)) { ++first; lit_after += !b.steady && b.sets <= 1 && gap(b, {-kHalf, 0, -kLong}, {kHalf, kHigh, kLong}) < 1 ? 1 : 0; }
            }
        }
        std::printf("    %s: %zu bricks faded up to frame %u, %u of the first %zu lit anew in the corridor, %zu lit with kept cells, at most %.3f of %.0f bricks a frame\n", t.name, faded, ends, lit_after, first, steady, most, budget);
        for (std::uint32_t f = 0; f < 2000 && !p.cells().stats().settled; ++f) {
            JAGE_CHECK(p.draw());
            for (const auto& b : p.cells().last_light().gathered) if (in_corridor(b)) walked.insert(key(b));
        }
        std::printf("    %s: %zu of the corridor's %zu bricks faded\n", t.name, dimmed.size(), walked.size());
        JAGE_CHECK(!walked.empty() && std::includes(dimmed.begin(), dimmed.end(), walked.begin(), walked.end()));
        JAGE_CHECK(faded > 0 && outside == 0 && ends <= 4);
        // the rest: what its light met through the doorway, and the background's brick
        JAGE_CHECK(first > 0 && lit_after * 4 >= first * 3 && steady > 0);
        JAGE_CHECK(most <= budget + 0.125);
    }
}

// Bug: the bricks a lamp's rays met had their direct light made anew besides the walk, in a frame ten times as dear as the walk's.
JAGE_TEST(clipmap, a_lamp_that_goes_out_gives_a_frame_no_work_besides_the_fade_and_the_walk_that_goes_on_when_it_ends) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Place p(false, t.tier, corridor());
        JAGE_CHECK(p.ok && p.settle());
        if (!p.ok) return;
        p.lamp(0, 0);
        std::uint32_t ends = 0, walks = 0, more = 0;
        for (std::uint32_t f = 1; f <= 20; ++f) {
            JAGE_CHECK(p.draw());
            const rn::ClipmapLightWork work = p.cells().last_light();
            if (!work.faded.empty()) ends = f;
            if (!work.gathered.empty() && walks == 0) walks = f;
            // a fade is two dispatches and the walk four
            const std::uint32_t known = (work.faded.empty() ? 0u : 2u) + (work.gathered.empty() ? 0u : 4u);
            more += p.cells().stats().dispatches == known ? 0 : 1;
        }
        std::printf("    %s: the fade ends in frame %u and the walk goes on in frame %u; %u frames with other work\n", t.name, ends, walks, more);
        JAGE_CHECK(ends > 0 && walks > 0 && walks <= ends + 1 && more == 0);
    }
}

// A lamp that flickers marks no bricks turn after turn: it owes the background's walks alone, and the light it left goes once it rests.
JAGE_TEST(clipmap, a_lamp_that_flickers_marks_no_set_and_counts_as_a_leap_when_it_rests) {
    Jobs jobs;
    for (const Tier& t : {kTiers[0], kTiers[2]}) {
        Place p(false, t.tier, corridor());
        JAGE_CHECK(p.ok && p.settle());
        if (!p.ok) return;
        const double budget = rn::scene_clipmap_tier_params(t.tier).light_bricks;
        double most = 0;
        std::uint32_t marks = 0, fades = 0, after = 0;
        for (std::uint32_t f = 1; f <= 320 && after == 0; ++f) {
            p.lamp(0, f <= 240 && f / 4 % 2 != 0 ? 1.0f : 0.0f);
            JAGE_CHECK(p.draw());
            const rn::SceneClipmapStats& st = p.cells().stats();
            const bool faded = !p.cells().last_light().faded.empty();
            most = std::max(most, p.spent());
            if (f > 120 && f <= 240) { marks += st.light_marked > 0 ? 1 : 0; fades += faded ? 1 : 0; }
            if (f > 240 && faded) after = f - 240;
        }
        std::printf("    %s: in the second half of 240 frames of flicker %u that marked a set and %u with a fade, the fade %u frames after the last turn, at most %.3f of %.0f bricks a frame\n", t.name, marks, fades, after, most, budget);
        JAGE_CHECK(marks == 0 && fades == 0 && after > 55 && after <= 65 && p.settle());
        JAGE_CHECK(most <= budget + 0.125);
    }
}

// Bug: a sun that went down left noon's light in the cells until the walk had come by; only what stood near the frame's own camera was first.
JAGE_TEST(clipmap, a_sun_that_goes_down_fades_every_lit_brick_from_each_eye_outward_within_the_budget) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Place p(false, t.tier, street());
        JAGE_CHECK(p.ok);
        if (!p.ok) return;
        const Point far{0, 1.6, -28};
        p.watch({static_cast<float>(far[0]), static_cast<float>(far[1]), static_cast<float>(far[2])}, 0);
        JAGE_CHECK(p.settle());
        const double budget = rn::scene_clipmap_tier_params(t.tier).light_bricks;
        const std::uint32_t lit = p.cells().stats().light_active;
        p.night();
        std::size_t faded = 0;
        double most = 0, dark = 1;
        std::uint32_t ends = 0;
        // a level after the other, each from the bricks round both eyes outward
        const auto& eye = p.scene.desc.eye;
        const std::vector<Point> eyes{{static_cast<double>(eye[0]), static_cast<double>(eye[1]), static_cast<double>(eye[2])}, far};
        std::pair<std::uint32_t, std::int32_t> last{0, 0};
        bool outward = true;
        for (std::uint32_t f = 1; f <= 30; ++f) {
            JAGE_CHECK(p.draw());
            const rn::ClipmapLightWork work = p.cells().last_light();
            most = std::max(most, p.spent());
            for (const auto& b : work.faded) {
                dark = std::min(dark, static_cast<double>(1 - b.sun));
                const std::pair<std::uint32_t, std::int32_t> at{b.brick.level, bricks_off(b.brick, eyes)};
                outward = outward && last <= at;
                last = at;
            }
            faded += work.faded.size();
            if (!work.faded.empty()) ends = f;
        }
        std::printf("    %s: %zu of %u lit bricks faded up to frame %u, %s, the least share taken %.3f, at most %.3f of %.0f bricks a frame\n", t.name, faded, lit, ends, outward ? "from both eyes outward" : "in another order", dark, most, budget);
        JAGE_CHECK(faded >= lit && dark > 0.999 && outward);
        JAGE_CHECK(ends <= static_cast<std::uint32_t>(std::ceil(static_cast<double>(faded) / 8 / budget)) + 1);
        JAGE_CHECK(most <= budget + 0.125);
    }
}

JAGE_TEST(clipmap, a_told_change_lights_its_box_first_and_without_a_box_everything_again) {
    Jobs jobs;
    Place p(false, rn::SceneClipmapTier::High, street());
    JAGE_CHECK(p.ok && p.settle());
    if (!p.ok) return;
    const Point lo{5.3, 0.1, 0.4}, hi{10.1, 2.5, 5.1};
    const auto work = [&] { JAGE_CHECK(p.draw()); return p.cells().last_light(); };
    JAGE_CHECK(work().gathered.empty());
    p.renderer->refresh_lighting({lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]});
    const rn::ClipmapLightWork told = work();
    std::size_t beside = 0, fresh = 0;
    for (const auto& b : told.gathered) { beside += gap(b, lo, hi) <= brick_side(b.level) ? 1 : 0; fresh += b.sets == 1 ? 1 : 0; }
    std::printf("    told of a room: %zu bricks lit, %zu in or beside it, %zu anew\n", told.gathered.size(), beside, fresh);
    // one brick a frame is the background's
    JAGE_CHECK(beside > 1 && beside + 1 >= told.gathered.size() && fresh >= beside);
    JAGE_CHECK(p.settle());
    const std::uint32_t active = p.cells().stats().light_active;
    p.renderer->refresh_lighting();
    std::size_t again = 0;
    for (std::uint32_t f = 0; f < 60; ++f) again += work().gathered.size();
    std::printf("    told of no place: %zu bricks lit in 60 frames, %u active\n", again, active);
    JAGE_CHECK(again >= active);
    // a box that is none changes nothing
    JAGE_CHECK(p.settle());
    const double nan = std::numeric_limits<double>::quiet_NaN();
    p.renderer->refresh_lighting({nan, 0, 0, 1, 1, 1});
    p.renderer->refresh_lighting({1, 0, 0, 0, 1, 1});
    JAGE_CHECK(work().gathered.empty());
}

namespace {
double mean_of(const std::vector<float>& px) {
    double sum = 0;
    for (std::size_t i = 1; i < px.size(); i += 4) sum += static_cast<double>(px[i]);
    return px.empty() ? 0 : sum / static_cast<double>(px.size() / 4);
}
std::vector<float> texture_of(Place& p) {
    jage::assets::Image image;
    JAGE_CHECK(p.renderer->read_render_texture(p.target, image));
    std::vector<float> out(image.pixels.size() / sizeof(float));
    std::memcpy(out.data(), image.pixels.data(), out.size() * sizeof(float));
    return out;
}
// the blocks of 8 x 8 pixels whose light lies furthest from the settled one, as shares of it: the one in twenty at either end
std::array<double, 2> blocks(const std::vector<float>& px, const std::vector<float>& rest) {
    std::vector<double> share;
    for (std::size_t y = 0; y + 8 <= Place::kSide; y += 8) for (std::size_t x = 0; x + 8 <= Place::kSide; x += 8) {
        double now = 0, want = 0;
        for (std::size_t i = 0; i < 64; ++i) { const std::size_t at = ((y + i / 8) * Place::kSide + x + i % 8) * 4 + 1; now += static_cast<double>(px[at]); want += static_cast<double>(rest[at]); }
        if (want > 0) share.push_back(now / want);
    }
    if (share.empty()) return {0, 0};
    std::sort(share.begin(), share.end());
    return {share[share.size() / 20], share[share.size() - 1 - share.size() / 20]};
}
}  // namespace

// Bug: a frame that only scaled bricks, with none of them gathered, recorded no pass, and its bricks counted as done.
JAGE_TEST(gigpu, a_frame_that_only_fades_takes_the_light_from_the_cells) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Place p(true, t.tier, street());
        if (!ready(p, "a frame that only fades")) return;
        JAGE_CHECK(p.settle());
        // the light the cells of the finest level hold
        const auto held = [&] {
            rn::SceneClipmap::Readback level;
            JAGE_CHECK(p.renderer->scene_clipmap()->read_level(0, level, p.error));
            double sum = 0;
            for (std::size_t i = 1; i < level.bounce.size(); i += 4) sum += rn::clipmap_half_to_double(level.bounce[i]);
            return sum;
        };
        p.night();
        double before = held(), after = before;
        std::size_t faded = 0;
        for (int f = 0; f < 10 && faded == 0; ++f) {
            before = held();
            JAGE_CHECK(p.draw());
            const rn::ClipmapLightWork work = p.cells().last_light();
            if (!work.gathered.empty()) continue;
            for (const rn::ClipmapLightWork::Fade& b : work.faded) faded += b.brick.level == 0 ? 1 : 0;
            after = held();
        }
        std::printf("    %s: %zu bricks faded and none gathered, their cells' light %.4g before and %.4g after\n", t.name, faded, before, after);
        JAGE_CHECK(faded > 0 && before > 0 && after < 0.99 * before);
    }
}

// Bug: the walk ends while a closed room still holds some of the light of its only lamp, and an eye that adapts sees it for good.
JAGE_TEST(gigpu, a_closed_room_whose_only_lamp_goes_out_keeps_no_light_even_round_a_corner) {
    Jobs jobs;
    for (const Tier& t : kTiers) {
        Place p(true, t.tier, closed_room());
        if (!ready(p, "a closed room")) return;
        JAGE_CHECK(p.settle() && p.draw());
        // the brightest cell in the room, and in the nook no ray of the lamp meets
        const auto most = [&](const Point& lo, const Point& hi, bool direct = false) {
            double out = 0;
            rn::SceneClipmap::Readback level;
            for (std::uint32_t l = 0; l < 3; ++l) {
                JAGE_CHECK(p.renderer->scene_clipmap()->read_level(l, level, p.error));
                out = std::max(out, brightest_in(level, direct ? level.direct : level.bounce, rn::scene_clipmap_voxel_size(l) * 2, lo, hi));
            }
            return out;
        };
        const Point lo{-2.5, 0, -2}, hi{2.5, kHigh, 2}, nook{1, 0, -2}, nook_end{2.5, kHigh, -1};
        const double lit = most(lo, hi), lit_nook = most(nook, nook_end), seen = mean_of(p.seen);
        const double own = most(lo, hi, true);
        p.lamp(0, 0);
        // in the frame the last brick fades no cell holds light, before the walk has come to most of them
        int f = 0;
        std::size_t faded = 0, walked = 0;
        double own_left = own, dimmed = lit;
        for (; f < 30; ++f) {
            JAGE_CHECK(p.draw());
            const rn::ClipmapLightWork work = p.cells().last_light();
            if (work.faded.empty()) break;
            faded += work.faded.size();
            walked += work.gathered.size();
            own_left = most(lo, hi, true);
            dimmed = most(lo, hi);
        }
        std::printf("    %s: the brightest direct light %.4g, when %zu bricks had faded and the walk had come to %zu, %.4g and %.4g bounced\n", t.name, own, faded, walked, own_left, dimmed);
        JAGE_CHECK(own > 0 && walked < faded / 2 && own_left == 0 && dimmed == 0);
        for (; f < 30; ++f) JAGE_CHECK(p.draw());
        const double left = most(lo, hi), left_nook = most(nook, nook_end), now = mean_of(p.seen);
        std::printf("    %s: the brightest cell %.4g, %.4g in the nook, the picture %.4g; 30 frames after the lamp went out %.4g, %.4g and %.4g\n", t.name, lit, lit_nook, seen, left, left_nook, now);
        JAGE_CHECK(lit > 0 && lit_nook > 0 && seen > 0 && left == 0 && left_nook == 0 && now == 0);
    }
}

// Bug: after a lamp went out or the sun went down the bounced light of the old state stood in closed rooms for seconds, in the corners longest.
JAGE_TEST(gigpu, the_bounced_light_follows_a_lamp_that_goes_out_and_a_sun_that_goes_down_within_60_frames) {
    Jobs jobs;
    for (const bool sun : {false, true}) for (const Tier& t : kTiers) {
        const rn::GiSceneDesc desc = sun ? street() : corridor();
        const auto second = [&](Place& p) { if (sun) p.watch({-1.5f, 1.6f, 6}, 0); else p.watch({static_cast<float>(kHalf + kWall + 1), 1.6f, -3.5f}, 200); };
        const auto change = [&](Place& p) { if (sun) p.night(); else p.lamp(0, 0); };
        Place rest(true, t.tier, desc);
        if (!ready(rest, "light that leaps")) return;
        second(rest);
        change(rest);
        JAGE_CHECK(rest.settle() && rest.draw());
        const std::vector<float> want = rest.seen, want2 = texture_of(rest);
        Place p(true, t.tier, desc);
        JAGE_CHECK(p.ok);
        second(p);
        JAGE_CHECK(p.settle() && p.draw());
        const double before = mean_of(p.seen) / mean_of(want), before2 = mean_of(texture_of(p)) / mean_of(want2);
        change(p);
        double stray = 0, most = 0;
        for (int f = 1; f <= 60; ++f) {
            JAGE_CHECK(p.draw());
            most = std::max(most, p.spent());
            // the room whose lamp stays on never leaves the span between its old and its new light
            if (!sun) { const double now = mean_of(texture_of(p)) / mean_of(want2); stray = std::max({stray, now - std::max(before2, 1.0), std::min(before2, 1.0) - now}); }
        }
        const double now = mean_of(p.seen) / mean_of(want), now2 = mean_of(texture_of(p)) / mean_of(want2);
        const std::array<double, 2> b = blocks(p.seen, want);
        std::printf("    %s, %s: over the settled light %.3f before, %.3f after 60 frames (blocks %.2f to %.2f); the second camera %.3f and %.3f, past its span by %.3f; at most %.3f bricks a frame\n", sun ? "sun down" : "lamp out", t.name, before, now, b[0], b[1], before2, now2, stray, most);
        JAGE_CHECK(std::fabs(now - 1) <= 0.08 && std::fabs(now2 - 1) <= 0.08);
        // one set more or less of the low tier's 32 rays moves a mean by 4 percent
        JAGE_CHECK(stray <= (t.tier == rn::SceneClipmapTier::Low ? 0.03 : 0.02) && most <= rn::scene_clipmap_tier_params(t.tier).light_bricks + 0.125);
    }
}
