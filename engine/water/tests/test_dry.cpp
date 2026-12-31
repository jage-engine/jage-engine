// Dry volumes (manual 37, "Dry volumes"): the sampler, buoyancy and wakes keep out of them, the index, the fields of meshes and masks,
// the masks made from ground, and volumes that stream in and out.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/held_import.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/test.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"

namespace wa = jage::water;
namespace p = jage::physics;
namespace e = jage::ecs;
namespace sc = jage::scene;
namespace st = jage::streaming;
using jage::scene::Transform;
using wa::Vec3;

namespace {
e::Entity sea(e::World& w, float level = 0, wa::OceanPreset preset = wa::OceanPreset::Storm) {
    wa::link_water_components();
    const e::Entity o = w.create<Transform, wa::Ocean>();
    w.get<Transform>(o)->position = {0, level, 0};
    w.get<wa::Ocean>(o)->preset = preset;
    w.get<wa::Ocean>(o)->weather = wa::WeatherLink::Manual;
    w.get<wa::Ocean>(o)->seed = 2026;
    return o;
}
e::Entity box(e::World& w, Vec3 at, Vec3 size) {
    const e::Entity b = w.create<Transform, wa::WaterExcluder>();
    w.get<Transform>(b)->position = at;
    w.get<wa::WaterExcluder>(b)->size = size;
    return b;
}
jage::schema::Quat yaw(float degrees) {
    const float half = degrees * 3.14159265f / 360;
    return {0, std::sin(half), 0, std::cos(half)};
}
bool wet(e::World& w, Vec3 at, std::uint64_t step = 600) {
    wa::SurfaceSample s;
    return wa::sample_water(w, at, step, 60, s);
}
std::uint64_t bits(e::World& w, Vec3 at, std::uint64_t step) {
    wa::SurfaceSample s;
    if (!wa::sample_water(w, at, step, 60, s)) return 0;
    return jage::core::xxh64(&s, offsetof(wa::SurfaceSample, surface), 1);
}
// a closed prism over a polygon of (x, z), wound outwards
void prism(const std::vector<wa::Vec2>& around, float y0, float y1, std::vector<Vec3>& v, std::vector<std::uint32_t>& i) {
    const auto n = static_cast<std::uint32_t>(around.size());
    for (const wa::Vec2& c : around) v.push_back({c.x, y0, c.y});
    for (const wa::Vec2& c : around) v.push_back({c.x, y1, c.y});
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::uint32_t a = k, b = (k + 1) % n;
        i.insert(i.end(), {a, a + n, b, b, a + n, b + n});
        if (k > 0 && k + 1 < n) i.insert(i.end(), {0, k, k + 1, n, n + k + 1, n + k});
    }
}
wa::HullMesh open_boat() {
    wa::HullMesh boat;
    prism({{-2, -3}, {2, -3}, {2, 3}, {-2, 3}}, -1, 1, boat.positions, boat.indices);
    for (std::size_t k = boat.indices.size(); k > 0; k -= 3)
        if (boat.indices[k - 3] >= 4 && boat.indices[k - 2] >= 4 && boat.indices[k - 1] >= 4)
            boat.indices.erase(boat.indices.begin() + static_cast<std::ptrdiff_t>(k - 3), boat.indices.begin() + static_cast<std::ptrdiff_t>(k));
    return boat;
}
void inland(e::World& w, bool river) {
    wa::link_water_components();
    if (!river) {
        const auto lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position.y = -4;
        w.get<wa::Water>(lake)->size = {240, 8, 240};
        return;
    }
    namespace sp = jage::spline;
    sp::link_spline_components();
    const auto body = w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    auto& line = *w.get<sp::Spline>(body);
    line.points.clear();
    for (float z : {-50.0f, 0.0f, 50.0f}) line.points.push_back({0, 0, z});
    auto& sweep = *w.get<sp::SplineSweep>(body);
    sweep.profile.clear();
    sweep.profile.push_back({-12, 0});
    sweep.profile.push_back({12, 0});
    w.get<wa::Water>(body)->kind = wa::WaterKind::River;
}
struct Said {
    std::vector<std::string> lines;
    jage::core::DiagnosticSink before = nullptr;
    void* before_user = nullptr;
    Said() {
        before = jage::core::diagnostic_sink(&before_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<Said*>(user)->lines.emplace_back(d.message); }, this);
    }
    ~Said() { jage::core::set_diagnostic_sink(before, before_user); }
    Said(const Said&) = delete;
    Said& operator=(const Said&) = delete;
};
}  // namespace

JAGE_TEST(dry_sampler, a_single_top_rim_closes_but_a_second_hole_is_named) {
    auto boat = open_boat();
    wa::HullMesh mesh;
    std::string error;
    wa::DryField field;
    JAGE_CHECK(wa::close_hull(boat, mesh, error) && mesh.indices.size() == 36 && boat.indices.size() == 30);
    JAGE_CHECK(wa::make_mesh_field(mesh.positions, mesh.indices, field, error));
    boat.indices.erase(boat.indices.begin() + 12, boat.indices.begin() + 15);
    JAGE_CHECK(!wa::close_hull(boat, mesh, error) && error.find("second hole") != std::string::npos && error.find("at (") != std::string::npos);
    JAGE_CHECK(wa::hull_outline(boat, mesh, error) && mesh.indices.size() == 128 * 3 && mesh.positions.size() == 66);
    JAGE_CHECK(wa::make_mesh_field(mesh.positions, mesh.indices, field, error));
    for (std::size_t k = 0; k < mesh.indices.size(); k += 3) {
        const float z = mesh.positions[mesh.indices[k]].z;
        if (z == mesh.positions[mesh.indices[k + 1]].z && z == mesh.positions[mesh.indices[k + 2]].z) JAGE_CHECK(std::fabs(z) == 3);
    }
    auto side = open_boat();
    side.indices.erase(side.indices.begin(), side.indices.begin() + 6);
    JAGE_CHECK(!wa::close_hull(side, mesh, error) && error.find("floor") != std::string::npos);
    auto pieces = open_boat();
    pieces.positions.insert(pieces.positions.end(), {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0.1f, 0}});
    pieces.indices.insert(pieces.indices.end(), {8, 9, 10, 8, 10, 11, 8, 11, 9, 9, 11, 10});
    JAGE_CHECK(!wa::close_hull(pieces, mesh, error) && error.find("separate piece") != std::string::npos);
    boat.indices[0] = 100;
    JAGE_CHECK(!wa::hull_outline(boat, mesh, error) && !wa::close_hull(boat, mesh, error));
}

JAGE_TEST(dry_sampler, a_moving_hull_cuts_a_lake_and_a_river_even_without_a_sea) {
    wa::HullMesh mesh;
    std::string error;
    JAGE_CHECK(wa::close_hull(open_boat(), mesh, error) && wa::bind_dry_mesh(0x5EA3, mesh.positions, mesh.indices));
    for (bool river : {false, true}) {
        e::World w;
        inland(w, river);
        const auto boat = box(w, {}, {4, 2, 6});
        auto& x = *w.get<wa::WaterExcluder>(boat);
        x.shape = wa::ExcluderShape::Mesh;
        x.mesh.id = 0x5EA3;
        JAGE_CHECK(wet(w, {0, 0, 0}));
        w.get<wa::WaterExcluder>(boat)->waters = wa::ExcluderWaters::All;
        for (int step = 0; step < 12; ++step) {
            const float z = static_cast<float>(step);
            auto& t = *w.get<Transform>(boat);
            t.position = {0, 0.35f * std::sin(z), z};
            t.rotation = yaw(13 * z);
            JAGE_CHECK(!wet(w, {0, 0, z}) && !wet(w, {0, 20, z}) && wet(w, {5, 0, z}));
            const auto dry = wa::dry_volumes(w);
            JAGE_CHECK(dry && !dry->excludes({0, 0, z}, 0, 0, true, boat) && dry->excludes({0, 1.8f, z}, 0, 1.8f, true));
        }
        JAGE_CHECK(wet(w, {0, 0, 0}));
        const auto held = wa::dry_volumes(w);
        w.get<wa::WaterExcluder>(boat)->waters = wa::ExcluderWaters::Off;
        JAGE_CHECK(wet(w, {0, 0, 11}));
        const auto off = wa::dry_volumes(w);
        JAGE_CHECK(off && held && held->field_generation == off->field_generation && !off->inland);
    }
    wa::forget_dry_asset(0x5EA3);
}

JAGE_TEST(dry_buoyancy, a_pond_below_the_sea_still_floats_a_body_in_a_basin) {
    e::World w;
    p::link_physics_components();
    sea(w, 6, wa::OceanPreset::Calm);
    inland(w, false);
    box(w, {0, 0, 0}, {10, 20, 10});
    const auto body = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
    w.get<Transform>(body)->position.y = 1;
    w.get<p::RigidBody>(body)->mass = 250;
    w.get<wa::Buoyant>(body)->points.push_back({{}, 0.5f});
    for (std::uint64_t s = 1; s <= 180; ++s) {
        wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60, 1.0f / 60);
        p::step(w, 1.0f / 60);
    }
    JAGE_CHECK(std::fabs(w.get_read<Transform>(body)->position.y) < 0.3f && w.get_read<wa::Buoyant>(body)->submerged > 0.1f);
    p::release(w);
}

JAGE_TEST(dry_buoyancy, a_hull_floats_while_its_cargo_rests_on_the_floor) {
    for (bool river : {false, true}) {
        e::World w;
        p::link_physics_components();
        inland(w, river);
        const auto hull = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant, wa::WaterExcluder>();
        w.get<p::Collider>(hull)->size = {4, 0.2f, 6};
        w.get<p::Collider>(hull)->center.y = -0.65f;
        w.get<p::RigidBody>(hull)->mass = 1000;
        w.get<wa::WaterExcluder>(hull)->waters = wa::ExcluderWaters::All;
        w.get<wa::WaterExcluder>(hull)->size = {4, 2, 6};
        for (float x : {-1.0f, 1.0f}) for (float z : {-2.0f, 2.0f}) w.get<wa::Buoyant>(hull)->points.push_back({{x, 0, z}, 0.5f});
        const auto cargo = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
        w.get<Transform>(cargo)->position.y = 1;
        w.get<p::Collider>(cargo)->size = {0.4f, 0.4f, 0.4f};
        w.get<p::RigidBody>(cargo)->mass = 20;
        w.get<wa::Buoyant>(cargo)->points.push_back({{}, 0.3f});
        for (std::uint64_t s = 1; s <= 180; ++s) {
            wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60, 1.0f / 60);
            p::step(w, 1.0f / 60);
        }
        const float y = w.get_read<Transform>(hull)->position.y;
        JAGE_CHECK(std::fabs(y) < 0.3f && w.get_read<wa::Buoyant>(hull)->submerged > 0.2f);
        JAGE_CHECK(std::fabs(w.get_read<Transform>(cargo)->position.y - y + 0.35f) < 0.05f && w.get_read<wa::Buoyant>(cargo)->submerged == 0);
        p::release(w);
    }
}

// Acceptance: a box below the crests holds no sea over ten seconds of a storm, neither at the water line nor where a crest stands over it
// or a trough under the level; a point beside it answers the bits it answers without the box.
JAGE_TEST(dry_sampler, a_box_keeps_the_sea_out_and_leaves_it_as_it_is_around) {
    e::World w, bare;
    sea(w);
    sea(bare);
    box(w, {40, -1, 10}, {20, 6, 12});
    float high = -100, low = 100;
    std::uint32_t inside = 0, differ = 0;
    for (std::uint64_t step = 600; step < 1200; step += 60) {
        for (const float x : {30.5f, 40.0f, 49.5f})
            for (const float z : {4.5f, 10.0f, 15.5f}) {
                wa::SurfaceSample s;
                JAGE_CHECK(wa::sample_water(bare, {x, 0, z}, step, 60, s));
                high = std::max(high, s.height);
                low = std::min(low, s.height);
                for (const float y : {-3.9f, 0.0f, 1.9f, 12.0f}) inside += wet(w, {x, y, z}, step) ? 1u : 0u;
            }
        for (const Vec3 q : {Vec3{29.9f, 0, 10}, Vec3{50.1f, -2, 10}, Vec3{40, 0, 3.9f}, Vec3{40, -20, 10}, Vec3{-300, 5, 900}}) differ += bits(w, q, step) != bits(bare, q, step) ? 1u : 0u;
    }
    std::printf("the sea over the box from %.2f to %.2f m: %u points inside have water, %u beside it differ\n", static_cast<double>(low), static_cast<double>(high), inside, differ);
    JAGE_CHECK(high > 2.2f && low < -1 && inside == 0 && differ == 0);
    // the sea at a point says so too
    const wa::SeaPoint in = wa::sea_point(w, 600, 60, {40, -1, 10}), out = wa::sea_point(w, 600, 60, {60, -1, 10});
    JAGE_CHECK(in.present && in.dry && out.present && !out.dry);
    // a volume wholly under the sea leaves the surface over it: the point over it has the sea, the one in it none
    e::World deep;
    sea(deep);
    box(deep, {0, -30, 0}, {20, 10, 20});
    JAGE_CHECK(wet(deep, {0, 0, 0}) && wet(deep, {0, -20, 0}) && !wet(deep, {0, -30, 0}) && wet(deep, {0, -40, 0}));
}

// Requirement: volumes that touch leave no seam, turned and scaled under a parent as well; a disabled one keeps nothing out.
JAGE_TEST(dry_sampler, volumes_that_touch_leave_no_seam_and_follow_their_parents) {
    e::World w;
    const e::Entity ocean = sea(w, 48.73f);
    (void)ocean;
    const e::Entity root = w.create<Transform>();
    w.get<Transform>(root)->position = {5170.25f, 48, -3303.5f};
    w.get<Transform>(root)->rotation = yaw(33);
    w.get<Transform>(root)->scale = {2, 1, 2};
    const e::Entity a = box(w, {0, 0, 0}, {10, 8, 6}), b = box(w, {7.5f, 0, 0}, {5, 8, 6});
    JAGE_CHECK(e::set_parent(w, a, root) && e::set_parent(w, b, root));
    const sc::Mat4 m = sc::world_matrix(w, root);
    std::uint32_t gaps = 0;
    for (int i = 0; i <= 4000; ++i) gaps += wet(w, m.transform_point({5 + 1e-4f * static_cast<float>(i % 41 - 20), 0.7f, -2.9f + 5.8f * static_cast<float>(i) / 4000})) ? 1u : 0u;
    std::printf("%u of 4001 points on the plane two boxes share have water\n", gaps);
    JAGE_CHECK(gaps == 0 && wet(w, m.transform_point({10.2f, 0.7f, 0})) && !wet(w, m.transform_point({9.9f, 0.7f, 0})));
    // the parent moves: the volumes go with it at once
    const Vec3 was = m.transform_point({0, 0.7f, 0});
    w.get<Transform>(root)->position.x += 200;
    JAGE_CHECK(wet(w, was) && !wet(w, {was.x + 200, was.y, was.z}));
    w.set_enabled(a, false);
    JAGE_CHECK(wet(w, {was.x + 200, was.y, was.z}));
    w.set_enabled(a, true);
    JAGE_CHECK(!wet(w, {was.x + 200, was.y, was.z}));
    const std::uint64_t builds = wa::dry_index_builds();
    for (int i = 0; i < 100; ++i) (void)wet(w, was);
    JAGE_CHECK(wa::dry_index_builds() == builds);
    w.destroy(a);
    w.destroy(b);
    JAGE_CHECK(wet(w, {was.x + 200, was.y, was.z}));
}

// Requirement: a lake or a pond that stands lower than the sea shows inside a volume, and the sea does not answer over it.
JAGE_TEST(dry_sampler, a_pond_lower_than_the_sea_stays) {
    e::World w;
    sea(w, 48.73f);
    const e::Entity pond = w.create<Transform, wa::Water>();
    w.get<Transform>(pond)->position = {0, 41, 0};
    w.get<wa::Water>(pond)->size = {20, 2, 20};
    wa::SurfaceSample s;
    JAGE_CHECK(wa::sample_water(w, {0, 41.5f, 0}, 600, 60, s) && s.surface != pond);
    box(w, {0, 45, 0}, {40, 12, 40});
    JAGE_CHECK(wa::sample_water(w, {0, 41.5f, 0}, 600, 60, s) && s.surface == pond && s.height == 42);
    JAGE_CHECK(!wet(w, {15, 41.5f, 0}));
}

// Acceptance: a closed mesh keeps the sea out of its inside alone (an L-shaped room), its flat walls where they stand; an open one is
// refused with its reason.
JAGE_TEST(dry_sampler, a_closed_mesh_keeps_the_sea_out_of_its_inside_alone) {
    std::vector<Vec3> v;
    std::vector<std::uint32_t> i;
    prism({{0, 0}, {0, 40}, {12, 40}, {12, 16}, {60, 16}, {60, 0}}, -6, 4, v, i);
    JAGE_CHECK(wa::bind_dry_mesh(0x5EA1, v, i));
    e::World w;
    sea(w);
    const e::Entity room = w.create<Transform, wa::WaterExcluder>();
    w.get<Transform>(room)->position = {100, 0, -50};
    w.get<Transform>(room)->rotation = yaw(20);
    w.get<wa::WaterExcluder>(room)->shape = wa::ExcluderShape::Mesh;
    w.get<wa::WaterExcluder>(room)->mesh.id = 0x5EA1;
    const sc::Mat4 m = sc::world_matrix(w, room);
    const auto at = [&](float x, float y, float z) { return m.transform_point({x, y, z}); };
    JAGE_CHECK(!wet(w, at(6, -1, 30)) && !wet(w, at(50, -5, 8)) && !wet(w, at(6, 0, 8)));
    JAGE_CHECK(wet(w, at(30, -1, 30)) && wet(w, at(-2, -1, 8)) && wet(w, at(30, -8, 8)));
    // along a wall 5 cm inside and outside of it, away from its corners
    std::uint32_t wrong = 0;
    for (float x = 20; x <= 52; x += 0.37f) wrong += (wet(w, at(x, -2, 15.95f)) ? 1u : 0u) + (wet(w, at(x, -2, 16.06f)) ? 0u : 1u);
    std::printf("the wall within 6 cm: %u of %d points wrong\n", wrong, 2 * static_cast<int>(32 / 0.37f + 1));
    JAGE_CHECK(wrong == 0);
    Said said;
    i.erase(i.begin() + 12, i.begin() + 15);  // a triangle of its floor
    JAGE_CHECK(!wa::bind_dry_mesh(0x5EA2, v, i) && said.lines.size() == 1 && said.lines[0].find("not closed") != std::string::npos);
    wa::forget_dry_asset(0x5EA1);
}

// Acceptance: a mask keeps the sea out where it is 0.5 or more, inside its rectangle and its height range, smooth between its texels.
JAGE_TEST(dry_sampler, a_mask_keeps_the_sea_out_inside_its_height_range) {
    // a disc of 40 m radius in 64 x 64 texels of 2 m, its border a ramp
    std::vector<std::uint8_t> disc(64 * 64);
    for (int z = 0; z < 64; ++z)
        for (int x = 0; x < 64; ++x) {
            const float r = std::hypot(static_cast<float>(x) * 2 - 63, static_cast<float>(z) * 2 - 63);
            disc[static_cast<std::size_t>(z * 64 + x)] = static_cast<std::uint8_t>(std::clamp(127.5f + (40 - r) * 127.5f / 6, 0.0f, 255.0f));
        }
    JAGE_CHECK(wa::bind_dry_mask(0x3A51, 64, 64, disc));
    e::World w;
    sea(w);
    const e::Entity basin = w.create<Transform, wa::WaterExcluder>();
    w.get<Transform>(basin)->position = {1000, -10, 500};
    wa::WaterExcluder& x = *w.get<wa::WaterExcluder>(basin);
    x.shape = wa::ExcluderShape::Mask;
    x.size = {128, 24, 128};
    x.mask.id = 0x3A51;
    double worst = 0;
    for (int k = 0; k < 360; k += 3) {
        const float a = static_cast<float>(k) * 3.14159265f / 180;
        float lo = 30, hi = 50;
        for (int n = 0; n < 20; ++n) {
            const float r = (lo + hi) / 2;
            (wet(w, {1000 + r * std::cos(a), -2, 500 + r * std::sin(a)}) ? hi : lo) = r;
        }
        worst = std::max(worst, std::fabs(static_cast<double>(lo) - 40.0));
    }
    std::printf("the border of a 40 m disc of 2 m texels lies within %.3f m\n", worst);
    JAGE_CHECK(worst < 0.08 && !wet(w, {1000, -21, 500}) && wet(w, {1000, -23, 500}) && !wet(w, {1000, 1, 500}) && wet(w, {1050, -2, 500}));
    // a mask no code and no project brings is said once and keeps nothing out
    Said said;
    w.get<wa::WaterExcluder>(basin)->mask.id = 0x3A52;
    JAGE_CHECK(wet(w, {1000, -2, 500}) && wet(w, {1000, -2, 500}) && said.lines.size() == 1 && said.lines[0].find("not bound") != std::string::npos);
    wa::forget_dry_asset(0x3A51);
}

// The masks of a world together take at most kMaxFieldBytes: the one past it is said by its id and keeps nothing out, the others stay.
JAGE_TEST(dry_sampler, the_fields_of_a_world_end_at_their_bound) {
    constexpr std::uint32_t kSide = 4096;
    const std::size_t fit = wa::kMaxFieldBytes / (std::size_t{kSide} * kSide);
    e::World w;
    sea(w, 0, wa::OceanPreset::Calm);
    for (std::size_t k = 0; k <= fit; ++k) {
        JAGE_CHECK(wa::bind_dry_mask(0x3B00 + k, kSide, kSide, std::vector<std::uint8_t>(std::size_t{kSide} * kSide, 255)));
        const e::Entity v = box(w, {static_cast<float>(k) * 100, 0, 0}, {40, 20, 40});
        w.get<wa::WaterExcluder>(v)->shape = wa::ExcluderShape::Mask;
        w.get<wa::WaterExcluder>(v)->mask.id = 0x3B00 + k;
    }
    Said said;
    JAGE_CHECK(!wet(w, {static_cast<float>(fit - 1) * 100, -2, 0}) && wet(w, {static_cast<float>(fit) * 100, -2, 0}));
    JAGE_CHECK(said.lines.size() == 1 && said.lines[0].find("128 MB") != std::string::npos);
    for (std::size_t k = 0; k <= fit; ++k) wa::forget_dry_asset(0x3B00 + k);
}

// Requirement: hundreds of volumes: 300 boxes and masks over 16 km answer what each asked by itself answers, the same bits everywhere.
JAGE_TEST(dry_sampler, three_hundred_volumes_answer_as_each_alone) {
    std::vector<std::uint8_t> half(16 * 16);
    for (std::size_t k = 0; k < half.size(); ++k) half[k] = static_cast<std::uint8_t>((k % 16) * 17);
    JAGE_CHECK(wa::bind_dry_mask(0x3A53, 16, 16, half));
    e::World w;
    sea(w);
    std::vector<std::pair<Vec3, Vec3>> at;
    std::vector<sc::Mat4> pose;
    std::uint32_t seed = 7;
    const auto next = [&](float lo, float hi) { seed = seed * 1664525u + 1013904223u; return lo + (hi - lo) * static_cast<float>(seed >> 8) / 16777216.0f; };
    for (int k = 0; k < 300; ++k) {
        const Vec3 where{next(-8000, 8000), next(-6, 2), next(-8000, 8000)}, size{next(4, 160), next(8, 40), next(4, 160)};
        const e::Entity b = box(w, k % 5 == 0 && k > 0 ? Vec3{at.back().first.x + 3, 0, at.back().first.z} : where, size);
        w.get<Transform>(b)->rotation = yaw(next(0, 360));
        if (k % 3 == 0) { w.get<wa::WaterExcluder>(b)->shape = wa::ExcluderShape::Mask; w.get<wa::WaterExcluder>(b)->mask.id = 0x3A53; }
        at.push_back({w.get<Transform>(b)->position, size});
        pose.push_back(sc::world_matrix(w, b));
    }
    const auto dry = wa::dry_volumes(w);
    JAGE_CHECK(dry != nullptr && dry->volumes.size() == 300);
    if (dry == nullptr) return;
    std::uint32_t wrong = 0, in = 0;
    std::uint64_t hash = 0;
    for (int k = 0; k < 60000; ++k) {
        const auto& [c, size] = at[static_cast<std::size_t>(k) % at.size()];
        const Vec3 q{c.x + next(-90, 90), next(-8, 8), c.z + next(-90, 90)};
        bool any = false;
        for (std::size_t i = 0; i < at.size() && !any; ++i) {
            const Vec3 l = pose[i].inverse().transform_point(q);
            const Vec3 h{at[i].second.x / 2 + 0.01f, at[i].second.y / 2 + 0.01f, at[i].second.z / 2 + 0.01f};
            if (std::fabs(std::fabs(l.x) - h.x) < 0.005f || std::fabs(std::fabs(l.y) - h.y) < 0.005f || std::fabs(std::fabs(l.z) - h.z) < 0.005f) { any = dry->contains(q); break; }
            any = std::fabs(l.x) < h.x && std::fabs(l.y) < h.y && std::fabs(l.z) < h.z && (i % 3 != 0 || l.x > 0.01f * at[i].second.x);
            if (i % 3 == 0 && std::fabs(l.x) <= 0.01f * at[i].second.x) { any = dry->contains(q); break; }
        }
        const bool got = dry->contains(q);
        wrong += got != any ? 1u : 0u;
        in += got ? 1u : 0u;
        hash = jage::core::xxh64(&got, sizeof got, hash);
    }
    std::printf("300 volumes: %u of 60000 points inside, %u unlike one by one; %zu tree nodes, %zu list entries; hash %016llx\n", in, wrong, dry->tree.size() / wa::DryVolumes::kNodeWords, dry->list.size(), static_cast<unsigned long long>(hash));
    JAGE_CHECK(wrong == 0 && in > 5000 && hash == 0xdf013416c0c1c0e0ull);
    wa::forget_dry_asset(0x3A53);
}

// Acceptance: a crate in a dry box falls to its floor and one beside it floats; a hull floats with its own dry inside; a vessel that drives
// through a dry basin lays no wake there.
JAGE_TEST(dry_buoyancy, a_crate_falls_in_a_dry_box_and_a_hull_floats_with_its_own) {
    e::World w;
    p::link_physics_components();
    sea(w, 0, wa::OceanPreset::Calm);
    box(w, {0, -38, 0}, {20, 80, 20});
    const auto crate = [&](float x) {
        const e::Entity c = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
        w.get<Transform>(c)->position = {x, 1, 0};
        w.get<p::RigidBody>(c)->mass = 400;
        w.get<p::RigidBody>(c)->allow_sleep = false;
        w.get<wa::Buoyant>(c)->points.push_back({{0, 0, 0}, 0.62f});
        return c;
    };
    const e::Entity in = crate(0), beside = crate(30), hull = crate(60);
    const e::Entity hold = box(w, {0, 0.2f, 0}, {3, 3, 3});
    JAGE_CHECK(e::set_parent(w, hold, hull));
    for (std::uint64_t s = 1; s <= 150; ++s) {
        wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60.0, 1.0f / 60);
        p::step(w, 1.0f / 60);
    }
    const auto y = [&](e::Entity c) { return static_cast<double>(w.get_read<Transform>(c)->position.y); };
    std::printf("after 2.5 s: in the box %.2f m, beside it %.2f m, the hull with its own dry hold %.2f m\n", y(in), y(beside), y(hull));
    JAGE_CHECK(y(in) < -20 && w.get_read<wa::Buoyant>(in)->submerged == 0);
    JAGE_CHECK(std::fabs(y(beside)) < 1 && std::fabs(y(hull)) < 1 && w.get_read<wa::Buoyant>(hull)->submerged > 0.1f);
    JAGE_CHECK(!wet(w, {static_cast<float>(60), static_cast<float>(y(hull)), 0}, 150));
    p::release(w);
}
JAGE_TEST(dry_buoyancy, a_body_beyond_the_river_does_not_float) {
    namespace sp = jage::spline;
    e::World w;
    p::link_physics_components();
    wa::link_water_components();
    sp::link_spline_components();
    const auto river = w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    auto& line = *w.get<sp::Spline>(river);
    line.points.clear();
    for (float z : {-50.0f, 0.0f, 50.0f}) line.points.push_back({0, 0, z});
    auto& sweep = *w.get<sp::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back({-12, 0});
    sweep.profile.push_back({12, 0});
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    const auto body = w.create<Transform, p::RigidBody, p::Collider, wa::Buoyant>();
    w.get<Transform>(body)->position = {0, -0.5f, 500};
    w.get<p::RigidBody>(body)->mass = 250;
    w.get<wa::Buoyant>(body)->points.push_back({{}, 0.5f});
    for (std::uint64_t s = 1; s <= 3; ++s) {
        wa::apply_buoyancy(w, s, 60, static_cast<double>(s) / 60, 1.0f / 60);
        p::step(w, 1.0f / 60);
    }
    JAGE_CHECK(w.get_read<wa::Buoyant>(body)->submerged == 0);
    p::release(w);
}

JAGE_TEST(dry_buoyancy, a_vessel_lays_a_wake_in_its_own_hull_but_not_in_another) {
    for (bool river : {false, true}) {
        e::World w;
        inland(w, river);
        const auto other = box(w, {0, 0, 10}, {6, 4, 6});
        w.get<wa::WaterExcluder>(other)->waters = wa::ExcluderWaters::All;
        auto boat = w.create<Transform, wa::WakeEmitter, wa::WaterExcluder>();
        w.get<wa::WaterExcluder>(boat)->waters = wa::ExcluderWaters::All;
        jage::sim::Simulation sim(w, 60);
        jage::sim::System mover;
        mover.name = "test.hull_mover";
        mover.subsystem = "water";
        mover.group = jage::sim::Group::Simulation;
        mover.user = &boat;
        mover.main = [](e::World& world, const jage::sim::Tick& tick, void* user) {
            world.get<Transform>(*static_cast<e::Entity*>(user))->position.z = static_cast<float>(5.0 * tick.elapsed);
        };
        std::string error;
        JAGE_CHECK(sim.add(std::move(mover), &error) != jage::sim::kNoSystem);
        (void)sim.run(120);
        const auto stopped = wa::wakes(w);
        JAGE_CHECK(stopped.size() == 1 && !stopped[0].samples.empty() && stopped[0].samples.front().speed == 0 && stopped[0].samples.front().propeller == 0);
        (void)sim.run(120);
        const auto moving = wa::wakes(w);
        JAGE_CHECK(moving.size() == 1 && !moving[0].samples.empty() && moving[0].samples.front().speed > 1);
    }
}
JAGE_TEST(dry_buoyancy, a_vessel_lays_no_wake_in_a_dry_basin) {
    e::World w;
    sea(w, 0, wa::OceanPreset::Calm);
    box(w, {40, 0, 0}, {40, 10, 40});
    e::Entity boat = w.create<Transform, wa::WakeEmitter>();
    jage::sim::Simulation sim(w, 60);
    jage::sim::System mover;
    mover.name = "test.dry_mover";
    mover.subsystem = "water";
    mover.group = jage::sim::Group::Simulation;
    mover.user = &boat;
    mover.main = [](e::World& world, const jage::sim::Tick& tick, void* user) { world.get<Transform>(*static_cast<e::Entity*>(user))->position = {static_cast<float>(5.0 * tick.elapsed), 0, 0}; };
    std::string error;
    JAGE_CHECK(sim.add(std::move(mover), &error) != jage::sim::kNoSystem);
    (void)sim.run(60 * 16);
    const std::vector<wa::WakeTrack> tracks = wa::wakes(w);
    JAGE_CHECK(tracks.size() == 1);
    std::uint32_t in = 0, out = 0, wrong = 0;
    if (tracks.size() == 1)
        for (const wa::WakeSample& s : tracks[0].samples) {
            const bool dry = s.x > 19.99 && s.x < 60.01;
            (dry ? in : out) += 1;
            if (s.x > 0.2 && (dry ? s.speed != 0 || s.propeller != 0 : std::fabs(s.speed - 5) > 0.01f)) ++wrong;
        }
    std::printf("%u samples in the basin at rest, %u in the sea, %u wrong\n", in, out, wrong);
    JAGE_CHECK(in > 10 && out > 10 && wrong == 0);
}

// Requirement: masks without hand work: the ground below the sea that higher ground encloses, one basin each, its border in the ground
// around it, between two basins half way; ground open to the edge stays sea.
JAGE_TEST(dry_basins, ground_below_the_sea_becomes_masks) {
    wa::GroundGrid g;
    g.width = 200;
    g.depth = 160;
    g.x = -1000;
    g.z = 400;
    g.spacing = 2;
    g.heights.resize(std::size_t{g.width} * g.depth);
    const auto dish = [](double x, double z, double cx, double cz, double r, double deep) { const double d = std::hypot(x - cx, z - cz) / r; return d < 1.6 ? deep * (d * d - 1) : 1e9; };
    for (std::uint32_t z = 0; z < g.depth; ++z)
        for (std::uint32_t x = 0; x < g.width; ++x) {
            const double wx = g.x + 2.0 * x, wz = g.z + 2.0 * z;
            double h = std::min({12.0, dish(wx, wz, -900, 480, 40, 20), dish(wx, wz, -780, 500, 30, 9), dish(wx, wz, -640, 520, 25, 6)});
            if (x < 6) h = -4;                    // the coast along the grid's edge
            g.heights[std::size_t{z} * g.width + x] = static_cast<float>(48.73 + h);
        }
    wa::BasinOptions o;
    o.level = 48.73;
    std::vector<wa::Basin> basins;
    std::string error;
    JAGE_CHECK(wa::find_basins(g, o, basins, error) && basins.size() == 3);
    if (basins.size() != 3) return;
    for (const wa::Basin& b : basins) std::printf("basin %.0f m2, %.1f m deep, mask %u x %u over %.0f x %.0f m\n", b.area, b.depth, b.width, b.height, b.max_x - b.min_x, b.max_z - b.min_z);
    JAGE_CHECK(std::fabs(basins[0].area - 3.14159 * 1600) < 120 && std::fabs(basins[0].depth - 20) < 0.3 && std::fabs(basins[2].area - 3.14159 * 625) < 90);
    // each as a volume: dry over all its ground below the level, and 8 m into the ground around it, wet on the coast
    e::World w;
    sea(w, 48.73f);
    for (std::size_t k = 0; k < basins.size(); ++k) {
        const wa::Basin& b = basins[k];
        JAGE_CHECK(wa::bind_dry_mask(0xBA00 + k, b.width, b.height, b.mask));
        const e::Entity v = w.create<Transform, wa::WaterExcluder>();
        w.get<Transform>(v)->position = {static_cast<float>((b.min_x + b.max_x) / 2), (b.bottom + b.top) / 2, static_cast<float>((b.min_z + b.max_z) / 2)};
        wa::WaterExcluder& x = *w.get<wa::WaterExcluder>(v);
        x.shape = wa::ExcluderShape::Mask;
        x.size = {static_cast<float>(b.max_x - b.min_x), b.top - b.bottom, static_cast<float>(b.max_z - b.min_z)};
        x.mask.id = 0xBA00 + k;
    }
    const auto dry = wa::dry_volumes(w);
    JAGE_CHECK(dry != nullptr);
    if (dry == nullptr) return;
    std::uint32_t missed = 0, coast = 0, below = 0;
    for (std::uint32_t z = 0; z < g.depth; ++z)
        for (std::uint32_t x = 0; x < g.width; ++x) {
            const float h = g.heights[std::size_t{z} * g.width + x];
            if (static_cast<double>(h) >= o.level) continue;
            const bool d = dry->sea_dry({static_cast<float>(g.x + 2.0 * x), 48.7f, static_cast<float>(g.z + 2.0 * z)}, 48.73f);
            if (x < 6) coast += d ? 1u : 0u;
            else { ++below; missed += d ? 0u : 1u; }
        }
    double worst = 0;
    for (int k = 0; k < 360; k += 5) {
        const double a = k * 3.14159265 / 180;
        double lo = 40, hi = 70;
        for (int n = 0; n < 20; ++n) { const double r = (lo + hi) / 2; (dry->sea_dry({static_cast<float>(-900 + r * std::cos(a)), 48.7f, static_cast<float>(480 + r * std::sin(a))}, 48.73f) ? lo : hi) = r; }
        if (std::fabs(a - 0) > 0.7 && std::fabs(a - 6.283) > 0.7) worst = std::max(worst, std::fabs(lo - 52));
    }
    std::printf("%u of %u samples of the basins' ground stay wet, %u of the coast dry; the border 12 m out lies within %.2f m of a circle\n", missed, below, coast, worst);
    JAGE_CHECK(missed == 0 && coast == 0 && worst < 1.6);
    wa::Basin all;
    JAGE_CHECK(wa::merge_basins(g, o, all, error) && all.width == g.width && std::fabs(all.area - basins[0].area - basins[1].area - basins[2].area) < 1e-6);
    for (std::size_t k = 0; k < basins.size(); ++k) wa::forget_dry_asset(0xBA00 + k);
}

// Acceptance: a volume streams in and out with its cell on a server without a GPU: the sea is there, gone in the tick the cell activates
// and back in the tick it leaves; a snapshot of the world and a moved origin keep it.
JAGE_TEST(dry_streamed, a_volume_comes_and_goes_with_its_cell) {
    p::link_physics_components();
    st::link_streaming_components();
    wa::link_water_components();
    const jage::test::TempDir folder("water-dry-streamed", false);
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 3;
    spec.cell = 64;
    spec.entities = sc::Distribution{4, 8, 8, 8, 40};
    spec.colliders = sc::Distribution{2, 4, 4, 4, 20};
    sc::WorldReport report;
    sc::Project project;
    std::string error;
    const bool made = sc::generate_synthetic_world(folder.path(), spec, report, error) && project.open(folder.path(), error);
    if (!made) std::printf("the world: %s\n", error.c_str());
    JAGE_CHECK(made);
    if (!made) return;
    using jage::core::json::Array;
    using jage::core::json::Object;
    using jage::core::json::Value;
    const auto vec = [](double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); };
    {
        std::string dir;
        std::vector<sc::Issue> issues;
        sc::Document doc;
        JAGE_CHECK(project.scene_path("world/000_000", "", dir, error) && doc.load(dir, issues));
        sc::Entity& v = doc.create("basin", sc::LocalId{}, sc::LocalId{}, 0x5100000000000321ull);
        v.components["Transform"] = Value(Object{{"position", vec(32, 0, 32)}});
        v.components["WaterExcluder"] = Value(Object{{"size", vec(20, 12, 20)}});
        JAGE_CHECK(doc.save(dir, issues) && project.open(folder.path(), error));
    }
    st::MemoryWorld packed;
    JAGE_CHECK(st::bake_memory_world(project, "world", packed, error));
    e::World w;
    sea(w);
    st::Residency residency;
    st::ResidencyProfile profile;
    profile.lead_ticks = 1;
    JAGE_CHECK(residency.attach(w, packed.parsed, packed.reader(), profile, error));
    sc::TransformSystem transforms;
    const e::Entity source = w.create<Transform, st::StreamingSource>();
    w.get<st::StreamingSource>(source)->activate_radius = 0;
    w.get<st::StreamingSource>(source)->load_radius = 0;
    w.get<st::StreamingSource>(source)->linger_s = 0;
    w.get<Transform>(source)->position = {160, 0, 160};
    std::uint64_t tick = 0;
    const std::uint32_t corner = packed.parsed.unit_of(0, 0);
    std::uint32_t wrong = 0, ticks = 0;
    const auto step = [&] {
        (void)transforms.update(w);
        residency.update(w, tick);
        residency.commit(w, tick);
        ++tick;
        ++ticks;
        wrong += wet(w, {32, 0, 32}, tick) == residency.activated(corner) ? 1u : 0u;
    };
    const auto until = [&](bool here) { for (int i = 0; i < 200 && residency.activated(corner) != here; ++i) step(); return residency.activated(corner) == here; };
    for (int i = 0; i < 20; ++i) step();
    JAGE_CHECK(!residency.activated(corner));
    for (int round = 0; round < 3; ++round) {
        w.get<Transform>(source)->position = {32, 0, 32};
        JAGE_CHECK(until(true));
        w.get<Transform>(source)->position = {160, 0, 160};
        JAGE_CHECK(until(false));
    }
    std::printf("%u ticks of a cell coming and going three times: the sea at its volume wrong in %u\n", ticks, wrong);
    JAGE_CHECK(wrong == 0);
    w.get<Transform>(source)->position = {32, 0, 32};
    JAGE_CHECK(until(true) && !wet(w, {32, 0, 32}));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error));
    const std::shared_ptr<const e::Snapshot> snapshot = e::Snapshot::open(std::move(bytes), error);
    e::World again;
    JAGE_CHECK(snapshot != nullptr && e::restore(again, *snapshot, error) && !wet(again, {32, 0, 32}) && wet(again, {60, 0, 32}));
}
JAGE_TEST(dry_streamed, a_moved_origin_takes_its_volumes_along) {
    e::World w;
    sea(w);
    const jage::core::Vec3d authored = jage::core::geo::to_ecef({54.5, 10.5, 0});
    const e::Entity origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    const e::Entity v = box(w, {3000, 0, -1200}, {20, 12, 20});
    sc::OriginWatch move(w);
    (void)move.moved();
    JAGE_CHECK(!wet(w, {3000, 0, -1200}) && wet(w, {3015, 0, -1200}));
    const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(54.5, 10.5, 90, 2500);
    const jage::core::Vec3d moved = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
    w.advance_tick();
    w.get<sc::SceneOrigin>(origin)->ecef = {moved.x, moved.y, moved.z};
    JAGE_CHECK(move.moved());
    Transform& t = *w.get<Transform>(v);
    t.position = move.map(t.position);
    t.rotation = move.map_rotation(t.rotation);
    const Vec3 in = move.map(Vec3{3009, 0, -1200}), out = move.map(Vec3{3011, 0, -1200});
    std::printf("the volume's middle now at %.2f, %.2f, %.2f\n", static_cast<double>(t.position.x), static_cast<double>(t.position.y), static_cast<double>(t.position.z));
    JAGE_CHECK(std::fabs(t.position.x) < 1000 && !wet(w, in) && wet(w, out));
}

namespace {
void held_field(bool mask) {
    namespace a = jage::assets;
    namespace pf = jage::platform;
    const jage::test::TempDir project("dry-import");
    const std::string path = mask ? "field.png" : "field.glb";
    const a::AssetId id{mask ? 0x7d13u : 0x7d14u};
    JAGE_CHECK(pf::create_directories(project.child("assets")));
    JAGE_CHECK(pf::write_text(project.child("assets.manifest.json"),
        R"({"version":1,"default_licence":"CC0","entries":[{"id":")" + id.str() + R"(","path":")" + path + R"("}]})"));
    if (mask) {
        a::Image image;
        image.width = image.height = 16;
        image.pixels.assign(16 * 16 * 4, 255);
        JAGE_CHECK(pf::write_file(project.child("assets/field.png"), a::encode_png(image)));
    } else {
        a::Model model;
        a::MeshPrimitive prim;
        std::vector<Vec3> positions;
        prism({{0, 0}, {0, 40}, {12, 40}, {12, 16}, {60, 16}, {60, 0}}, -6, 4, positions, prim.indices);
        for (const auto v : positions) prim.positions.push_back({v.x, v.y, v.z});
        model.meshes.push_back(a::MeshData{"volume", {prim}});
        model.nodes.emplace_back().mesh = 0;
        JAGE_CHECK(pf::write_file(project.child("assets/field.glb"), a::save_glb(model)));
    }
    a::Database db(project.path());
    JAGE_CHECK(db.open());
    db.ensure_indexed();
    const wa::DryAsset field{id.value, mask ? wa::ExcluderShape::Mask : wa::ExcluderShape::Mesh};
    int calls = 0;
    auto previous = wa::set_dry_binder([&](std::span<const wa::DryAsset> wanted) {
        ++calls;
        (void)wa::bind_dry_assets(db, wanted);
    });
    jage::test::HeldImport held(path);
    {
        const jage::core::FrameThread frame("dry field");
        JAGE_CHECK(!wa::dry_field(field));
        JAGE_CHECK(!wa::dry_field(field) && calls == 1);
    }
    JAGE_CHECK(held.entered());
    held.release();
    const jage::test::HangDeadline deadline(15);
    while (!db.idle() && deadline.open()) pf::sleep_ns(1'000'000);
    JAGE_CHECK(wa::dry_field(field) && calls == 1 && jage::core::frame_load_waits().count == 0);
    wa::forget_dry_asset(field.asset);
    wa::set_dry_binder(std::move(previous));
}
}  // namespace

JAGE_TEST(dry_sampler, a_mesh_arrives_without_a_second_bind) { held_field(false); }
JAGE_TEST(dry_sampler, a_mask_arrives_without_a_second_bind) { held_field(true); }
