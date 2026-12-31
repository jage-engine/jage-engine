// water.render.dry, the drawn sea around dry volumes (manual 37, "Dry volumes"): each tier's border, the ground inside, the room's
// window, the sea before and after a volume came and went.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "dry_capture.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"
#include "jage/water/dry.hpp"
#include "jage/spline/spline.hpp"

namespace wa = jage::water;
namespace wd = jage::water::detail;
namespace rn = jage::renderer;
namespace e = jage::ecs;

namespace {
struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    ~Rig() { if (r) wa::detach_renderer(*r); }
};
bool rig(Rig& g) {
    g.dev = jage::test::create_native_device("water-dry-test", false, "dry volumes");
    if (!g.dev) return false;
    g.r = std::make_unique<rn::Renderer>(*g.dev);
    std::string error;
    if (!g.r->init(error)) { std::printf("    %s\n", error.c_str()); return false; }
    wa::attach_renderer(*g.r);
    return true;
}
constexpr const char* kTier[4] = {"auto", "low", "medium", "high"};
constexpr wa::OceanTier kTiers[3] = {wa::OceanTier::Low, wa::OceanTier::Medium, wa::OceanTier::High};
}  // namespace

JAGE_TEST(dry, the_moving_boats_floor_shows_on_lake_and_river) {
    Rig g;
    if (!rig(g)) return;
    for (bool river : {false, true}) {
        e::World world;
        std::string error;
        const auto sc = wd::build_quay(world, *g.r, wa::OceanTier::High, false, false, error);
        JAGE_CHECK(error.empty() && sc.volumes.size() == 1);
        if (!error.empty() || sc.volumes.empty()) return;
        e::Entity body;
        {
            e::Query waters(world, e::QueryDesc{{e::type_id<wa::Water>()}, {}, {}, {}, false});
            for (const auto& chunk : waters.chunks()) if (chunk.count) body = chunk.entities()[0];
        }
        using jage::scene::Transform;
        if (river) {
            world.destroy(body);
            namespace sp = jage::spline;
            sp::link_spline_components();
            body = world.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
            world.get<wa::Water>(body)->kind = wa::WaterKind::River;
            auto& line = *world.get<sp::Spline>(body);
            line.points.clear();
            line.points.push_back({0, 0, -40});
            line.points.push_back({0, 0, 40});
            auto& sweep = *world.get<sp::SplineSweep>(body);
            sweep.profile.clear();
            sweep.profile.push_back({-10, 0});
            sweep.profile.push_back({10, 0});
        }
        wd::look_down(world, sc, 0, 0, 6);
        const auto settings = wd::dry_settings(240, 240, wa::OceanTier::High);
        const auto read = [&](std::vector<std::uint8_t>& image, bool dry) {
            std::vector<float> z;
            std::uint32_t width = 0, height = 0;
            if (!wd::settle_frames(world, *g.r, settings, image, error) || !wa::read_front_depth(*g.r, z, width, height) || z.empty()) return false;
            return (z[std::size_t{height / 2} * width + width * 3 / 5] > 1e29f) == dry;
        };
        std::vector<std::uint8_t> wet, cut, floor;
        wd::enable_volumes(world, sc, false);
        JAGE_CHECK(read(wet, false));
        wd::enable_volumes(world, sc, true);
        JAGE_CHECK(read(cut, true));
        world.set_enabled(body, false);
        JAGE_CHECK(wd::settle_frames(world, *g.r, settings, floor, error));
        world.set_enabled(body, true);
        if (cut.size() != 240 * 240 * 4 || wet.size() != cut.size() || floor.size() != cut.size()) { JAGE_CHECK(false); return; }
        int changed = 0, unchanged = 0;
        for (int y = 112; y < 128; ++y) for (int x = 138; x < 150; ++x) {
            const auto i = static_cast<std::size_t>((y * 240 + x) * 4);
            changed += std::equal(&cut[i], &cut[i] + 3, &wet[i]) ? 0 : 1;
            unchanged += std::equal(&cut[i], &cut[i] + 3, &floor[i]) ? 1 : 0;
        }
        JAGE_CHECK(changed > 150 && unchanged > 150);
        for (float heave : {0.25f, -0.3f}) {
            wa::clear_wakes(world);
            wa::submit_wake(world, wa::steady_wake(0, 0, 90, 5, 0, 12, static_cast<double>(100 + heave), 10, 3, 0.5f, 0.5f));
            auto& at = world.get<Transform>(sc.volumes.front())->position;
            for (auto part : sc.boat_parts) world.get<Transform>(part)->position.y += heave - at.y;
            at.y = heave;
            JAGE_CHECK(read(cut, true));
        }
        wa::clear_wakes(world);
        if (!river) {
            world.get<wa::WaterExcluder>(sc.volumes.front())->waters = wa::ExcluderWaters::Sea;
            const auto sea = world.create<Transform, wa::Ocean>();
            world.get<wa::Ocean>(sea)->preset = wa::OceanPreset::Calm;
            world.get<Transform>(sea)->position.y = 3;
            const auto basin = world.create<Transform, wa::WaterExcluder>();
            world.get<wa::WaterExcluder>(basin)->size = {30, 30, 30};
            JAGE_CHECK(read(wet, false));
            world.set_enabled(body, false);
            JAGE_CHECK(read(cut, true));
            world.set_enabled(body, true);
            wd::look_from(world, sc, {"hold", wd::DryPlace::Pit, {1, -0.75, 0}, {1, 0, 3}, 55});
            JAGE_CHECK(wd::settle_frames(world, *g.r, settings, wet, error) && wa::render_stats(*g.r).lens == rn::WaterLens::Under);
            world.get<wa::WaterExcluder>(sc.volumes.front())->waters = wa::ExcluderWaters::All;
            JAGE_CHECK(wd::settle_frames(world, *g.r, settings, cut, error) && wa::render_stats(*g.r).lens == rn::WaterLens::DryVolume);
        }
        wd::release_dry_place(*g.r, sc);
    }
}

JAGE_TEST(dry, a_round_hull_darkens_only_the_water_it_touches) {
    Rig g;
    if (!rig(g)) return;
    e::World world;
    wa::link_water_components();
    using jage::scene::Transform;
    wd::DryScene sc;
    sc.camera = wd::add_stage(world, wa::OceanTier::Low, false);
    wd::look_down(world, sc, 0, 0, 4);
    const auto lake = world.create<Transform, wa::Water>();
    world.get<Transform>(lake)->position.y = -4;
    world.get<wa::Water>(lake)->size = {100, 8, 100};
    wa::HullMesh source, mesh;
    constexpr std::uint32_t n = 48;
    source.positions.push_back({0, -0.5f, 0});
    for (std::uint32_t k = 0; k < n; ++k) {
        const double a = 6.283185307179586 * k / n;
        for (float y : {-0.5f, 0.5f}) source.positions.push_back({static_cast<float>(2 * std::cos(a)), y, static_cast<float>(2 * std::sin(a))});
        const auto i = 1 + 2 * k, j = 1 + 2 * ((k + 1) % n);
        source.indices.insert(source.indices.end(), {0, i, j, i, i + 1, j, j, i + 1, j + 1});
    }
    std::string error;
    JAGE_CHECK(wa::close_hull(source, mesh, error) && wa::bind_dry_mesh(0x5EA4, mesh.positions, mesh.indices));
    const auto boat = world.create<Transform, wa::WaterExcluder>();
    auto& x = *world.get<wa::WaterExcluder>(boat);
    x.shape = wa::ExcluderShape::Mesh;
    x.mesh.id = 0x5EA4;
    x.waters = wa::ExcluderWaters::All;
    const auto settings = wd::dry_settings(320, 320, wa::OceanTier::Low);
    std::vector<std::uint8_t> open, cut, up;
    world.set_enabled(boat, false);
    JAGE_CHECK(wd::settle_frames(world, *g.r, settings, open, error));
    world.set_enabled(boat, true);
    JAGE_CHECK(wd::settle_frames(world, *g.r, settings, cut, error));
    auto& t = *world.get<Transform>(boat);
    t.position.y = 0.45f;
    t.rotation = {0, 0, 0.17410814f, 0.98472655f};
    JAGE_CHECK(wd::settle_frames(world, *g.r, settings, up, error));
    wa::forget_dry_asset(0x5EA4);
    if (open.size() != 320 * 320 * 4 || cut.size() != open.size() || up.size() != open.size()) { JAGE_CHECK(false); return; }
    double loss[2]{}, pixels[2]{};
    int wrong = 0;
    for (int y = 0; y < 320; ++y) for (int col = 0; col < 320; ++col) {
        const double u = (col - 159.5) / 40, v = (y - 159.5) / 40, r = std::hypot(u, v);
        const auto i = static_cast<std::size_t>((y * 320 + col) * 4);
        const auto light = [i](const auto& image) { return image[i] + image[i + 1] + image[i + 2]; };
        const int delta = light(open) - light(cut);
        if ((r > 2.6 && std::abs(delta) > 3) || (u > 1.65 && std::abs(light(open) - light(up)) > 3)) ++wrong;
        if (r < 2.025 || r > 2.12) continue;
        const bool diagonal = std::fabs(std::fabs(u) - std::fabs(v)) < 0.36;
        if (!diagonal && std::min(std::fabs(u), std::fabs(v)) > 0.25) continue;
        const int part = diagonal ? 1 : 0;
        pixels[part] += 1;
        loss[part] += delta;
    }
    const double axis = loss[0] / std::max(1.0, pixels[0]), diagonal = loss[1] / std::max(1.0, pixels[1]);
    std::printf("    contact RGB loss at 0 and 45 degrees %.2f %.2f, changed beyond or below lifted bow %d\n", axis, diagonal, wrong);
    JAGE_CHECK(axis > 2 && diagonal > 2 && std::fabs(axis - diagonal) < 0.25 * std::max(axis, diagonal) && wrong == 0);
}

// Every camera of the four places at every tier: no sea at a point inside a volume, and outside the sea of a world without volumes, bit for bit.
JAGE_TEST(dry, the_sea_ends_at_the_volumes_and_keeps_its_bits_outside) {
    Rig g;
    if (!rig(g)) return;
    std::string error;
    for (std::size_t place = 0; place < wd::kDryPlaces.size(); ++place)
        for (const wa::OceanTier tier : kTiers) {
            e::World w;
            const wd::DryScene sc = wd::build_dry_place(w, *g.r, static_cast<wd::DryPlace>(place), tier, false);
            wd::DryCheck all;
            for (const wd::DryEye& eye : wd::dry_eyes()) {
                if (static_cast<std::size_t>(eye.place) != place) continue;
                wd::DryCheck c;
                const bool ok = wd::check_dry_view(w, *g.r, sc, eye, wd::dry_settings(320, 180, tier), c, error);
                if (!ok) std::printf("    %s: %s\n", eye.name.c_str(), error.c_str());
                JAGE_CHECK(ok);
                if (c.wrong != 0) std::printf("    %s at %s: %u wrong\n", eye.name.c_str(), kTier[static_cast<std::size_t>(tier)], c.wrong);
                all.kept += c.kept; all.gone += c.gone; all.border += c.border; all.wrong += c.wrong;
            }
            std::printf("    %s at %s: %u pixels of sea kept, %u gone, %u at the border, %u wrong\n", wd::kDryPlaces[place], kTier[static_cast<std::size_t>(tier)], all.kept, all.gone, all.border, all.wrong);
            JAGE_CHECK(all.wrong == 0 && all.kept > 2000 && all.gone > 2000 && all.border < all.kept / 20);
            wd::release_dry_place(*g.r, sc);
        }
    JAGE_CHECK(jage::rhi::gpu_error_text(*g.dev).empty());
}

// The ground of a dry place looks as in a world without an ocean: no foam, no surf, no wet sand, no reflection of the sea.
JAGE_TEST(dry, dry_ground_looks_as_without_an_ocean) {
    Rig g;
    if (!rig(g)) return;
    std::string error;
    for (const wd::DryPlace place : {wd::DryPlace::Pit, wd::DryPlace::Caisson, wd::DryPlace::Basin})
        for (const wa::OceanTier tier : kTiers) {
            e::World w;
            const wd::DryScene sc = wd::build_dry_place(w, *g.r, place, tier, false);
            wd::DryGround c;
            JAGE_CHECK(wd::check_dry_ground(w, *g.r, sc, place, wd::dry_settings(200, 200, tier), c, error));
            std::printf("    %s at %s: %u pixels of dry ground, %u changed by the sea, %u of the sea beside it\n", wd::kDryPlaces[static_cast<std::size_t>(place)], kTier[static_cast<std::size_t>(tier)], c.dry, c.changed, c.sea);
            JAGE_CHECK(c.changed == 0 && c.dry > 2000 && c.sea > 2000);
            wd::release_dry_place(*g.r, sc);
        }
}

// From inside the closed room the sea shows through the window alone.
JAGE_TEST(dry, a_room_below_the_sea_shows_it_through_its_window) {
    Rig g;
    if (!rig(g)) return;
    std::string error;
    for (const wa::OceanTier tier : kTiers) {
        e::World w;
        const wd::DryScene sc = wd::build_dry_place(w, *g.r, wd::DryPlace::Hall, tier, false);
        for (const wd::DryEye& eye : wd::dry_eyes()) {
            if (eye.name != "hall" && eye.name != "hall-window" && eye.name != "hall-tunnel") continue;
            wd::DryWindow c;
            JAGE_CHECK(wd::check_dry_window(w, *g.r, sc, eye, wd::dry_settings(320, 180, tier), c, error));
            std::printf("    %s at %s: the sea in %u pixels of the window, %u of the walls\n", eye.name.c_str(), kTier[static_cast<std::size_t>(tier)], c.through, c.inside);
            JAGE_CHECK(c.inside == 0 && (eye.name != "hall-window" || c.through > 500));
        }
        wd::release_dry_place(*g.r, sc);
    }
}

// A cell streams in with its volume and out again: the frames before and after it are the same bits, and one whose volumes lie out of
// view is the frame without them.
JAGE_TEST(dry, a_volume_that_came_and_went_leaves_the_sea_as_it_was) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    const wd::DryScene sc = wd::build_dry_place(w, *g.r, wd::DryPlace::Pit, wa::OceanTier::High, false);
    wd::look_from(w, sc, wd::dry_eyes().front());
    const rn::RenderSettings s = wd::dry_settings(320, 180, wa::OceanTier::High);
    const auto shoot = [&] {
        std::vector<std::uint8_t> px;
        std::string error;
        g.r->reset_history();
        for (int k = 0; k < 3; ++k) {
            jage::scene::TransformSystem transforms;
            (void)transforms.update(w);
            if (!g.r->render_to_image(w, s, px, error)) { std::printf("    %s\n", error.c_str()); px.clear(); }
        }
        return px;
    };
    wd::enable_volumes(w, sc, false);
    const std::vector<std::uint8_t> before = shoot();
    const std::uint32_t none = wa::render_stats(*g.r).dry_volumes;
    wd::enable_volumes(w, sc, true);
    const std::vector<std::uint8_t> with = shoot();
    const wa::RenderStats there = wa::render_stats(*g.r);
    std::vector<std::uint8_t> again = shoot();
    const std::uint64_t uploads = wa::render_stats(*g.r).dry_uploads;
    for (const e::Entity v : sc.volumes) w.get<jage::scene::Transform>(v)->position.x += 40000;
    const std::vector<std::uint8_t> away = shoot();
    const std::uint32_t far_off = wa::render_stats(*g.r).dry_volumes;
    for (const e::Entity v : sc.volumes) w.destroy(v);
    const std::vector<std::uint8_t> after = shoot();
    std::printf("    %u volumes in view, %llu bytes, %llu uploads; %u away\n", there.dry_volumes, static_cast<unsigned long long>(there.dry_bytes), static_cast<unsigned long long>(uploads), far_off);
    JAGE_CHECK(!before.empty() && before != with && with == again && before == after && before == away);
    JAGE_CHECK(none == 0 && there.dry_volumes == 2 && there.dry_bytes > 0 && uploads == there.dry_uploads && far_off == 0);
    wd::release_dry_place(*g.r, sc);
}
