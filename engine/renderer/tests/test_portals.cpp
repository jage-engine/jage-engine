// Cells and portals (manual 15, "Cells and portals"): the walk through open doors, both stages alike, frames alike with it off.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/portal_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/schema/schema.hpp"
#include "jage/streaming/index.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;
namespace st = jage::streaming;

namespace {

std::size_t pixels_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return a.size() / 4 + 1;
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) if (std::memcmp(&a[i], &b[i], 4) != 0) ++n;
    return n;
}

// distinct colours of a frame: a lit room shows many, a black or cleared frame one
std::size_t colours(const std::vector<std::uint8_t>& a) {
    std::set<std::uint32_t> seen;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) seen.insert(static_cast<std::uint32_t>(a[i]) | static_cast<std::uint32_t>(a[i + 1]) << 8 | static_cast<std::uint32_t>(a[i + 2]) << 16);
    return seen.size();
}

struct Rooms {
    std::unique_ptr<rn::Renderer> r;
    ecs::World world;
    rn::PortalScene scene;
    bool build(jage::rhi::Device& dev, const rn::PortalSceneOptions& options, std::string& error) {
        r = std::make_unique<rn::Renderer>(dev);
        return r->init(error) && rn::build_portal_scene(*r, world, options, scene, error);
    }
};

rn::RenderSettings settings_for(rn::Portals portals, rn::CullStage stage) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180;
    s.portals = portals;
    s.cull_stage = stage;
    s.sun_shadow_cache = false;
    return s;
}

std::vector<rn::CullStage> stages_of(const jage::rhi::Device& dev) {
    std::vector<rn::CullStage> stages = {rn::CullStage::Cpu};
    if (rn::gpu_cull_capable(dev.capabilities())) stages.push_back(rn::CullStage::Gpu);
    return stages;
}

// the messages of one severity naming `what` while it lives; the sink before it afterwards
struct Count {
    jage::core::Severity severity;
    std::string_view what;
    std::uint32_t n = 0;
    jage::core::DiagnosticSink previous = nullptr;
    void* previous_user = nullptr;
    Count(jage::core::Severity s, std::string_view w) : severity(s), what(w) {
        previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto& c = *static_cast<Count*>(u);
            if (d.severity == c.severity && d.message.find(c.what) != std::string_view::npos) ++c.n;
        }, this);
    }
    ~Count() { jage::core::set_diagnostic_sink(previous, previous_user); }
    Count(const Count&) = delete;
    Count& operator=(const Count&) = delete;
};

// the camera's path: down room 0, a turn toward a side wall, into room 1 and back
struct Pose { std::uint32_t room; float back, yaw; };
constexpr Pose kPath[] = {{0, 4, 0}, {0, 1, 8}, {0, 1, 40}, {0, -3, -5}, {1, 3, 0}, {1, 3, 170}, {0, 4, 0}};

// A version 3 index written by hand: a 2 x 1 grid of 64 m cells, graph chunks 2 and 3 on rooms 1 and 2 of the portal scene,
// a door from grid chunk 0 into chunk 2 at door 0, a door turned 90 degrees about z from 2 to 3 at door 1, a teleporter 2 to 3.
std::vector<std::uint8_t> two_rooms_index() {
    std::vector<st::ChunkRecord> records(4);
    const char* names[] = {"a", "b", "c", "d"};
    std::string strings_of_names;
    std::vector<std::uint32_t> table;
    for (std::uint32_t c = 0; c < 4; ++c) {
        records[c].name = static_cast<std::uint32_t>(strings_of_names.size());
        records[c].layers = 1;
        strings_of_names += names[c];
        strings_of_names.push_back('\0');
        table.push_back(records[c].name);
        table.push_back(c);
    }
    records[0].x = 0; records[1].x = 1;
    records[1].cover[0] = records[1].cover[2] = 1;
    for (std::uint32_t c = 2; c < 4; ++c) {
        st::ChunkRecord& r = records[c];
        r.x = r.z = st::kGraphCoordinate;
        r.flags = st::flags::kGraph;
        const float z1 = c == 2 ? -6.0f : -18.0f;
        r.min[0] = -6.4f; r.min[1] = -0.4f; r.min[2] = z1 - 12.0f;
        r.max[0] = 6.4f; r.max[1] = 4.4f; r.max[2] = z1;
    }
    std::vector<st::PortalRecord> portals(3);
    const float s45 = std::sqrt(0.5f);
    const auto portal = [&](std::size_t i, std::uint32_t from, std::uint32_t to, st::PortalKind kind, std::uint16_t vertices, std::uint32_t first, float z, float rz, float rw) {
        st::PortalRecord& r = portals[i];
        r.from = from; r.to = to; r.kind = static_cast<std::uint16_t>(kind); r.vertices = vertices; r.first = first;
        r.position[0] = 0; r.position[1] = 1.25f; r.position[2] = z;
        r.rotation[2] = rz; r.rotation[3] = rw;
    };
    portal(0, 0, 2, st::PortalKind::Door, 4, 0, -6, 0, 1);
    portal(1, 2, 3, st::PortalKind::Door, 4, 4, -18, s45, s45);
    portal(2, 2, 3, st::PortalKind::Teleporter, 3, 8, -12, 0, 1);
    portals[2].destination[2] = -24;
    const float points[] = {-1, -1.25f, 1, -1.25f, 1, 1.25f, -1, 1.25f, -1.25f, -1, 1.25f, -1, 1.25f, 1, -1.25f, 1, 0, 0, 1, 0, 0, 1};
    std::vector<std::uint8_t> section6(portals.size() * sizeof(st::PortalRecord) + sizeof points);
    std::memcpy(section6.data(), portals.data(), portals.size() * sizeof(st::PortalRecord));
    std::memcpy(section6.data() + portals.size() * sizeof(st::PortalRecord), points, sizeof points);
    std::vector<std::uint8_t> b(st::kHeaderBytes + 5 * st::kSectionEntryBytes, 0);
    std::uint32_t entry_at = 0;
    const auto put = [&](std::size_t at, const void* v, std::size_t bytes) { std::memcpy(b.data() + at, v, bytes); };
    const auto section = [&](std::uint32_t id, std::uint32_t items, const void* data, std::size_t bytes) {
        while (b.size() % 8 != 0) b.push_back(0);
        const std::uint32_t entry[4] = {id, items, static_cast<std::uint32_t>(b.size()), static_cast<std::uint32_t>(bytes)};
        put(st::kHeaderBytes + entry_at++ * st::kSectionEntryBytes, entry, sizeof entry);
        const auto* p8 = static_cast<const std::uint8_t*>(data);
        b.insert(b.end(), p8, p8 + bytes);
    };
    put(0, st::kIndexMagic, 8);
    const std::uint32_t head[6] = {st::kIndexVersionGraph, 1, 4, 5, 2, 1};
    put(8, head, sizeof head);
    const double grid[3] = {-64, -48, 64};
    put(32, grid, sizeof grid);
    const std::uint32_t tail[2] = {1, 2};
    put(56, tail, sizeof tail);
    section(1, 4, records.data(), records.size() * sizeof(st::ChunkRecord));
    const std::vector<std::uint32_t> offsets(5, 0);
    section(2, 0, offsets.data(), offsets.size() * 4);
    std::vector<std::uint8_t> nam(table.size() * 4);
    std::memcpy(nam.data(), table.data(), nam.size());
    nam.insert(nam.end(), strings_of_names.begin(), strings_of_names.end());
    section(3, 4, nam.data(), nam.size());
    const char strings[] = "{x:03}_{z:03}\0base";
    section(4, 2, strings, sizeof strings);
    section(6, 3, section6.data(), section6.size());
    while (b.size() % 8 != 0) b.push_back(0);
    const jage::core::Sha256 footer = jage::core::sha256(b);
    b.insert(b.end(), footer.bytes.begin(), footer.bytes.end());
    return b;
}

bool near(const jage::schema::Vec3& a, float x, float y, float z) { return std::fabs(a.x - x) < 1e-5f && std::fabs(a.y - y) < 1e-5f && std::fabs(a.z - z) < 1e-5f; }

}  // namespace

JAGE_TEST(portals, sealed_hall_has_no_direct_sun_passes) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sealed-hall", true);
    if (!jage::test::require_graphics_device(dev, "sun in a hall")) return;
    Rooms room;
    rn::PortalSceneOptions options;
    options.rooms = 1;
    std::string error;
    const bool ready = room.build(*dev, options, error);
    JAGE_CHECK(ready);
    if (!ready) return;
    room.world.get<rn::OcclusionCell>(room.scene.cells[0])->half_extents = {6.5f, 2.5f, 6.5f};
    room.world.get<rn::Light>(room.scene.sun)->shadows = true;
    room.world.advance_tick();
    auto s = settings_for(rn::Portals::On, rn::CullStage::Cpu);
    s.depth_normals_prepass = s.shadows = s.sun_visibility = true;
    s.contact_shadows = rn::ContactShadowsTier::High;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(room.r->render_to_image(room.world, s, pixels, error));
    const auto& st = room.r->stats();
    std::printf("    cascades %u, contacts %d, visibility %d\n", st.sun_shadow_views_rendered, static_cast<int>(st.contact_shadows), st.sun_visibility);
    JAGE_CHECK(st.portal_cells_visible == 1 && !pixels.empty());
    JAGE_CHECK(st.sun_shadow_views_rendered == 0 && st.contact_shadows == rn::ContactShadowsTier::Off && !st.sun_visibility);
}

JAGE_TEST(portals, frames_are_byte_equal_with_portals_on_and_off_where_every_cell_is_seen) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    if (rn::refusal_test::skips(*dev, "culling.portals")) return;
    std::string error;
    for (const rn::CullStage stage : stages_of(*dev)) {
        Rooms on, off;
        rn::PortalSceneOptions options;
        options.rooms = 5;
        options.props_per_side = 4;
        JAGE_CHECK(on.build(*dev, options, error) && off.build(*dev, options, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::uint64_t culled = 0;
        for (const Pose& p : kPath) {
            rn::place_portal_scene_camera(on.world, on.scene, p.room, p.back, p.yaw);
            rn::place_portal_scene_camera(off.world, off.scene, p.room, p.back, p.yaw);
            std::vector<std::uint8_t> a, b;
            JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, stage), a, error));
            JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Portals::Off, stage), b, error));
            const std::size_t apart = pixels_apart(a, b);
            JAGE_CHECK(colours(a) >= 32);
            if (apart != 0) std::printf("    %s stage, room %u yaw %g: %zu pixels apart\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", p.room, static_cast<double>(p.yaw), apart);
            JAGE_CHECK(apart == 0);
            JAGE_CHECK(on.r->stats().portal_cells == 5 && off.r->stats().portal_instances_culled == 0);
            culled += on.r->stats().portal_instances_culled;
        }
        // the open doors' apertures leave out what lies beside them in the rooms beyond
        std::printf("    %s stage: %llu instances culled by the walk over %zu frames\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", static_cast<unsigned long long>(culled), std::size(kPath));
        JAGE_CHECK(culled > 0);
    }
}

JAGE_TEST(portals, a_shut_door_hides_the_cells_past_it_and_an_opened_one_shows_them_in_the_same_frame) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    if (rn::refusal_test::skips(*dev, "culling.portals")) return;
    std::string error;
    for (const rn::CullStage stage : stages_of(*dev)) {
        Rooms on, off;
        rn::PortalSceneOptions options;
        options.rooms = 4;
        options.props_per_side = 3;
        JAGE_CHECK(on.build(*dev, options, error) && off.build(*dev, options, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, stage), a, error));
        rn::set_portal_scene_door(on.world, on.scene, 0, false);
        rn::set_portal_scene_door(off.world, off.scene, 0, false);
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, stage), a, error));
        JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Portals::Off, stage), b, error));
        const rn::RenderStats shut = on.r->stats();
        std::printf("    shut: %u cells seen, %u instances culled, %u visible against %u with the walk off\n", shut.portal_cells_visible, shut.portal_instances_culled, shut.visible, off.r->stats().visible);
        JAGE_CHECK(shut.portal_cells_visible == 1 && shut.portal_portals_open == 2);
        // the props and floors of rooms 1 to 3
        JAGE_CHECK(shut.portal_instances_culled >= 3 * (on.scene.props_per_room + 1));
        JAGE_CHECK(shut.visible + shut.portal_instances_culled == off.r->stats().visible);
        JAGE_CHECK(pixels_apart(a, b) == 0);
        rn::set_portal_scene_door(on.world, on.scene, 0, true);
        rn::set_portal_scene_door(off.world, off.scene, 0, true);
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, stage), a, error));
        JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Portals::Off, stage), b, error));
        JAGE_CHECK(on.r->stats().portal_cells_visible == 4 && on.r->stats().portal_portals_open == 3);
        JAGE_CHECK(on.r->stats().portal_instances_culled < shut.portal_instances_culled);
        JAGE_CHECK(pixels_apart(a, b) == 0);
    }
}

JAGE_TEST(portals, both_stages_list_the_same_entries_through_three_portals_in_a_row) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    if (!rn::gpu_cull_capable(dev->capabilities())) { std::printf("    no GPU cull stage on this device: one stage to compare\n"); return; }
    std::string error;
    Rooms cpu, gpu;
    rn::PortalSceneOptions options;
    options.rooms = 4;
    options.props_per_side = 5;
    JAGE_CHECK(cpu.build(*dev, options, error) && gpu.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    for (const float yaw : {0.0f, 3.0f, -6.0f}) {
        rn::place_portal_scene_camera(cpu.world, cpu.scene, 0, 5, yaw);
        rn::place_portal_scene_camera(gpu.world, gpu.scene, 0, 5, yaw);
        std::vector<std::uint8_t> a, b;
        std::vector<std::uint32_t> la, lb;
        JAGE_CHECK(cpu.r->render_to_image(cpu.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error) && cpu.r->cull_lists(la, error));
        JAGE_CHECK(gpu.r->render_to_image(gpu.world, settings_for(rn::Portals::On, rn::CullStage::Gpu), b, error) && gpu.r->cull_lists(lb, error));
        JAGE_CHECK(gpu.r->stats().gpu_cull && !cpu.r->stats().gpu_cull);
        JAGE_CHECK(cpu.r->stats().portal_cells_visible == 4);
        JAGE_CHECK(cpu.r->stats().portal_instances_culled > 0);
        JAGE_CHECK(cpu.r->stats().portal_instances_culled == gpu.r->stats().portal_instances_culled);
        JAGE_CHECK(cpu.r->stats().visible == gpu.r->stats().visible);
        JAGE_CHECK(la == lb);
        JAGE_CHECK(pixels_apart(a, b) == 0);
    }
}

JAGE_TEST(portals, a_renderer_across_a_cell_border_is_drawn_whatever_the_walk_reaches) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    std::string error;
    Rooms on;
    rn::PortalSceneOptions options;
    options.rooms = 3;
    options.props_per_side = 2;
    JAGE_CHECK(on.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // a beam through the shut door's wall, half in room 1 and half in room 2, and its twin wholly in room 2
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    for (const float z : {-18.0f, -24.0f}) {
        const ecs::Entity e = on.world.create(types);
        on.world.get<jage::scene::Transform>(e)->position = {4, 1, z};
        on.world.get<jage::scene::Transform>(e)->scale = {0.5f, 0.5f, 3};
        rn::MeshRenderer* mr = on.world.get<rn::MeshRenderer>(e);
        *mr = *on.world.get_read<rn::MeshRenderer>(on.scene.props.front());
    }
    rn::set_portal_scene_door(on.world, on.scene, 0, false);
    std::vector<std::uint8_t> a;
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
    const std::uint32_t culled = on.r->stats().portal_instances_culled;
    std::printf("    %u instances culled, %u cells seen\n", culled, on.r->stats().portal_cells_visible);
    // rooms 1 and 2: their props and floors, and the beam inside room 2; the one across the border stays
    JAGE_CHECK(culled == 2 * (on.scene.props_per_room + 1) + 1);
}

JAGE_TEST(portals, a_walk_past_its_arena_shows_every_cell_and_warns_once) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    std::string error;
    Rooms on;
    rn::PortalSceneOptions options;
    options.rooms = 20;
    options.props_per_side = 1;
    JAGE_CHECK(on.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::vector<std::uint8_t> a;
    std::uint32_t warnings = 0;
    {
        const Count count(jage::core::Severity::Warning, "portal walk");
        for (int k = 0; k < 2; ++k) JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
        warnings = count.n;
    }
    // nineteen doors in a row are deeper than the walk goes: every cell is shown, one warning for the camera
    JAGE_CHECK(on.r->stats().portal_walk_overflow);
    JAGE_CHECK(!on.r->stats().portal_sun_skipped);
    JAGE_CHECK(on.r->stats().portal_cells_visible == 20 && on.r->stats().portal_instances_culled == 0);
    JAGE_CHECK(warnings == 1);
}

JAGE_TEST(portals, an_authored_portal_with_one_cell_on_both_sides_is_refused_and_shows_that_cell) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    std::string error;
    Rooms on;
    rn::PortalSceneOptions options;
    options.rooms = 3;
    options.props_per_side = 2;
    JAGE_CHECK(on.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    rn::set_portal_scene_door(on.world, on.scene, 0, false);
    rn::set_portal_scene_door(on.world, on.scene, 1, false);
    // the second door's portal moved into the middle of room 2
    on.world.get<jage::scene::Transform>(on.scene.portals[1])->position = {0, 1.25f, -24};
    on.world.advance_tick();
    std::uint32_t errors = 0;
    std::vector<std::uint8_t> a;
    {
        const Count count(jage::core::Severity::Error, "OcclusionPortal");
        for (int k = 0; k < 2; ++k) JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
        // another door opened and shut again changes the portals but names the refused one no more
        for (const bool open : {true, false}) {
            rn::set_portal_scene_door(on.world, on.scene, 0, open);
            on.world.advance_tick();
            JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
        }
        errors = count.n;
    }
    std::printf("    %u errors, %u portals, %u cells seen, %u instances culled\n", errors, on.r->stats().portal_portals, on.r->stats().portal_cells_visible, on.r->stats().portal_instances_culled);
    JAGE_CHECK(errors == 1);
    JAGE_CHECK(!on.r->stats().portal_sun_skipped);
    JAGE_CHECK(on.r->stats().portal_portals == 1);
    // room 0 and room 2, whose refused portal shows it; room 1 behind the shut door is hidden
    JAGE_CHECK(on.r->stats().portal_cells_visible == 2);
    JAGE_CHECK(on.r->stats().portal_instances_culled == on.scene.props_per_room + 1);
}

JAGE_TEST(portals, the_sealed_cells_check_names_a_shut_door_without_its_leaf) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    std::string error;
    // the camera walks room 0 toward its door and turns to the right
    const rn::FlightKey keys[] = {{0, 0, 1.6, 4, 0, -2}, {4, 0, 1.6, -2, 0, -2}, {6, 0, 1.6, -2, -30, -2}};
    for (const bool leaf : {true, false}) {
        const rn::OcclusionCheckLoad load = [leaf](rn::Renderer& r, ecs::World& world, rn::RenderSettings& settings, std::string& err) {
            rn::PortalScene scene;
            rn::PortalSceneOptions options;
            options.rooms = 3;
            options.props_per_side = 3;
            if (!rn::build_portal_scene(r, world, options, scene, err)) return false;
            rn::set_portal_scene_door(world, scene, 0, false);
            if (!leaf) { world.destroy(scene.panels[0]); world.advance_tick(); }
            settings = rn::test_scene_settings();
            return true;
        };
        std::vector<rn::OcclusionCheckState> states;
        JAGE_CHECK(rn::occlusion_check(*dev, load, keys, 160, 90, states, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        JAGE_CHECK(states.size() == 3 && states[0].name == "portals" && states[0].frames == 7);
        if (states.empty()) return;
        std::printf("    leaf %s: %u of %u frames differ with the walk, %llu instances culled\n", leaf ? "in place" : "gone", states[0].differing, states[0].frames, static_cast<unsigned long long>(states[0].portal_culled));
        JAGE_CHECK(states[0].portal_culled > 0);
        if (leaf) JAGE_CHECK(states[0].differing == 0);
        else JAGE_CHECK(states[0].differing > 0 && states[0].first_frame == 0);
    }
}

JAGE_TEST(portals, a_cell_reached_through_three_apertures_walks_on_with_their_union_when_the_middle_one_comes_last) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    std::string error;
    Rooms on, off;
    rn::PortalSceneOptions options;
    options.rooms = 4;
    options.props_per_side = 3;
    JAGE_CHECK(on.build(*dev, options, error) && off.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // door 0 split into a middle, a left and a right aperture; the walk pops the middle one last
    on.world.get<rn::OcclusionPortal>(on.scene.portals[0])->points = {{-0.375f, -1.25f}, {0.375f, 1.25f}};
    const ecs::TypeId types[] = {ecs::type_id<jage::scene::Transform>(), ecs::type_id<rn::OcclusionPortal>()};
    for (const float side : {-1.0f, 1.0f}) {
        const ecs::Entity e = on.world.create(types);
        on.world.get<jage::scene::Transform>(e)->position = {0, 1.25f, -6};
        rn::OcclusionPortal* p = on.world.get<rn::OcclusionPortal>(e);
        p->points = {{side < 0 ? -1.0f : 0.375f, -1.25f}, {side < 0 ? -0.375f : 1.0f, 1.25f}};
    }
    on.world.advance_tick();
    for (const rn::CullStage stage : stages_of(*dev)) {
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, stage), a, error));
        JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Portals::Off, stage), b, error));
        const rn::RenderStats st = on.r->stats();
        std::printf("    %s stage: %u cells seen of %u, %u portals, %u steps, %u instances culled, %zu pixels apart\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", st.portal_cells_visible, st.portal_cells, st.portal_portals, st.portal_walk_steps, st.portal_instances_culled, pixels_apart(a, b));
        // door 3 behind door 2 shows only through the middle aperture: room 3 is reached through the union of the other two
        JAGE_CHECK(st.portal_portals == 5 && st.portal_cells_visible == 4);
        JAGE_CHECK(colours(a) >= 32);
        JAGE_CHECK(pixels_apart(a, b) == 0);
    }
}

JAGE_TEST(portals, a_world_index_gives_its_graph_chunks_as_cells_and_its_doors_as_portals_that_shut_in_the_same_frame) {
    const jage::test::QuietDevices quiet;
    st::WorldIndex index;
    std::string error;
    JAGE_CHECK(st::WorldIndex::parse(two_rooms_index(), index, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    const rn::OcclusionGraph graph = rn::world_index_occlusion_graph(index);
    JAGE_CHECK(graph.cells.size() == 2 && graph.portals.size() == 2);
    if (graph.cells.size() != 2 || graph.portals.size() != 2) return;
    JAGE_CHECK(graph.cells[0].id == 2 && graph.cells[1].id == 3);
    JAGE_CHECK(near(graph.cells[0].lo, -6.4f, -0.4f, -18) && near(graph.cells[0].hi, 6.4f, 4.4f, -6));
    JAGE_CHECK(near(graph.cells[1].lo, -6.4f, -0.4f, -30) && near(graph.cells[1].hi, 6.4f, 4.4f, -18));
    // the door into grid chunk 0 has the outside on its side; the teleporter is no portal
    JAGE_CHECK(graph.portals[0].a == rn::OcclusionGraph::kOutside && graph.portals[0].b == 0 && graph.portals[0].count == 4);
    JAGE_CHECK(graph.portals[1].a == 0 && graph.portals[1].b == 1 && graph.portals[1].count == 4);
    JAGE_CHECK(near(graph.portals[0].points[0], -1, 0, -6) && near(graph.portals[0].points[2], 1, 2.5f, -6));
    // turned 90 degrees about z: (u, v) lands on (-v, u)
    JAGE_CHECK(near(graph.portals[1].points[0], 1, 0, -18) && near(graph.portals[1].points[2], -1, 2.5f, -18));
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    Rooms on, off;
    rn::PortalSceneOptions options;
    options.rooms = 3;
    options.props_per_side = 3;
    options.cells = false;
    JAGE_CHECK(on.build(*dev, options, error) && off.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    on.r->set_occlusion_graph(on.world, graph);
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
    JAGE_CHECK(on.r->stats().portal_cells == 2 && on.r->stats().portal_cells_visible == 2 && on.r->stats().portal_portals_open == 2);
    const std::uint32_t open_culled = on.r->stats().portal_instances_culled;
    // door 1 shut with its leaf: room 2 goes in the frame after the call
    rn::set_portal_scene_door(on.world, on.scene, 1, false);
    rn::set_portal_scene_door(off.world, off.scene, 1, false);
    JAGE_CHECK(on.r->set_portal_open(on.world, 1, false));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
    JAGE_CHECK(off.r->render_to_image(off.world, settings_for(rn::Portals::Off, rn::CullStage::Cpu), b, error));
    const rn::RenderStats shut = on.r->stats();
    std::printf("    open: %u instances culled; shut: %u cells seen, %u portals open, %u instances culled\n", open_culled, shut.portal_cells_visible, shut.portal_portals_open, shut.portal_instances_culled);
    JAGE_CHECK(shut.portal_cells_visible == 1 && shut.portal_portals_open == 1);
    // room 2's props and floor, and those of room 1 beside door 0's aperture
    JAGE_CHECK(shut.portal_instances_culled > on.scene.props_per_room + 1 && shut.portal_instances_culled > open_culled);
    JAGE_CHECK(shut.visible + shut.portal_instances_culled == off.r->stats().visible);
    JAGE_CHECK(pixels_apart(a, b) == 0);
    // the same graph again, as a release swap hands it over: the door keeps its aperture and stays shut
    on.r->set_occlusion_graph(on.world, rn::world_index_occlusion_graph(index));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), a, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 1 && on.r->stats().portal_portals_open == 1);
    JAGE_CHECK(!on.r->set_portal_open(on.world, 2, false));
}

// Restoring two snapshots with equal row counts and different portal open states or cell places must rebuild the portal graph.
JAGE_TEST(portals, restored_snapshots_with_different_portal_states_or_cell_places_rebuild_the_graph) {
    const jage::test::QuietDevices quiet;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("portal-tests", true);
    if (!jage::test::require_graphics_device(dev, "cells and portals")) return;
    if (rn::refusal_test::skips(*dev, "culling.portals")) return;
    std::string error;
    Rooms on;
    rn::PortalSceneOptions options;
    options.rooms = 4;
    options.props_per_side = 3;
    JAGE_CHECK(on.build(*dev, options, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }

    std::vector<std::uint8_t> img;
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells == 4 && on.r->stats().portal_cells_visible == 4 && on.r->stats().portal_portals_open == 3);

    // Snapshot A: all three doors open.
    std::vector<std::uint8_t> bytes_a;
    JAGE_CHECK(ecs::capture(on.world, bytes_a, error));
    const auto snap_a = ecs::Snapshot::open(std::move(bytes_a), error);
    JAGE_CHECK(snap_a != nullptr);

    // Snapshot B: same row counts, door 0 shut.
    on.world.advance_tick();
    rn::set_portal_scene_door(on.world, on.scene, 0, false);
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 1 && on.r->stats().portal_portals_open == 2);
    std::vector<std::uint8_t> bytes_b;
    JAGE_CHECK(ecs::capture(on.world, bytes_b, error));
    const auto snap_b = ecs::Snapshot::open(std::move(bytes_b), error);
    JAGE_CHECK(snap_b != nullptr);

    // Snapshot C: same row counts, all doors open, cell 3 moved away so it disconnects from door 2.
    JAGE_CHECK(ecs::restore(on.world, *snap_a, error));
    on.world.advance_tick();
    {
        ecs::Query cq(on.world, ecs::QueryDesc{{ecs::type_id<rn::OcclusionCell>(), ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, false});
        ecs::Entity farthest{};
        float min_z = 1e9f;
        for (ecs::ChunkView& v : cq.chunks()) {
            const auto ents = v.entities();
            const auto tfs = v.get_read<jage::scene::Transform>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (tfs[r].position.z < min_z) { min_z = tfs[r].position.z; farthest = ents[r]; }
            }
        }
        JAGE_CHECK(farthest.valid());
        on.world.get<jage::scene::Transform>(farthest)->position.x += 200.0f;
    }
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    const std::uint32_t moved_visible = on.r->stats().portal_cells_visible;
    JAGE_CHECK(moved_visible == 3);
    std::vector<std::uint8_t> bytes_c;
    JAGE_CHECK(ecs::capture(on.world, bytes_c, error));
    const auto snap_c = ecs::Snapshot::open(std::move(bytes_c), error);
    JAGE_CHECK(snap_c != nullptr);

    // Restore A then B in turn: equal row counts and restored stamps == 1 must still rebuild the portal graph.
    JAGE_CHECK(ecs::restore(on.world, *snap_a, error));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 4 && on.r->stats().portal_portals_open == 3);

    JAGE_CHECK(ecs::restore(on.world, *snap_b, error));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 1 && on.r->stats().portal_portals_open == 2);

    // Restore A then C in turn: cell signature must also notice the moved cell.
    JAGE_CHECK(ecs::restore(on.world, *snap_a, error));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 4 && on.r->stats().portal_portals_open == 3);

    JAGE_CHECK(ecs::restore(on.world, *snap_c, error));
    JAGE_CHECK(on.r->render_to_image(on.world, settings_for(rn::Portals::On, rn::CullStage::Cpu), img, error));
    JAGE_CHECK(on.r->stats().portal_cells_visible == 3);
}

namespace {
struct Hall {
    Rooms view, reference;
    rn::RenderSettings settings;
    std::string error;
    std::vector<std::uint8_t> pixels;
    bool visibility = false;

    bool start(jage::rhi::Device& dev, std::string_view tier = "high") {
        for (auto* room : {&view, &reference}) {
            room->r = std::make_unique<rn::Renderer>(dev);
            if (!room->r->init(error)) return false;
            rn::build_sun_hall(*room->r, room->world, room->scene);
        }
        settings = rn::test_scene_settings();
        rn::sun_hall_settings(settings, tier);
        settings.width = 224;
        settings.height = 126;
        settings.shadow_atlas = 1024;
        settings.contact_shadows_temporal = false;
        visibility = settings.sun_visibility && !dev.capabilities().transient_attachments && dev.capabilities().binding != jage::rhi::BindingModel::TextureSlots;
        return true;
    }

    template<class Change> void change(Change change) {
        for (auto* room : {&view, &reference}) {
            change(room->world, room->scene);
            room->world.advance_tick();
        }
    }

    void frame(bool skip, bool fresh = false) {
        const bool ok = view.r->render_to_image(view.world, settings, pixels, error);
        JAGE_CHECK(ok);
        if (!ok) return;
        auto always = settings;
        always.portals = rn::Portals::Off;
        // A sealed view stops tracking sun casters. Draw its control on one grid until both track again.
        if (skip) always.sun_shadow_cache = false;
        else reference.r->empty_sun_shadow_cache();
        if (fresh) reference.r->reset_contact_shadows_history();
        std::vector<std::uint8_t> expected;
        JAGE_CHECK(reference.r->render_to_image(reference.world, always, expected, error));
        JAGE_CHECK(!pixels.empty() && pixels.size() == expected.size());
        int largest = 0;
        for (std::size_t i = 0; i < std::min(pixels.size(), expected.size()); ++i)
            largest = std::max(largest, std::abs(static_cast<int>(pixels[i]) - static_cast<int>(expected[i])));
        const auto& s = view.r->stats();
        const auto& ref = reference.r->stats();
        std::printf("    skip %d, sun views %u, contact %d, visibility %d, largest channel difference %d\n",
                    s.portal_sun_skipped, s.sun_shadow_views_rendered, s.sun_contact, s.sun_visibility, largest);
        JAGE_CHECK(largest <= 1);
        JAGE_CHECK(!ref.portal_sun_skipped && ref.sun_shadow_views_rendered > 0 && ref.sun_shadow_views_cached == 0);
        JAGE_CHECK(ref.sun_contact == (settings.contact_shadows != rn::ContactShadowsTier::Off));
        JAGE_CHECK(ref.sun_visibility == visibility);
        JAGE_CHECK(s.portal_sun_skipped == skip);
        JAGE_CHECK(s.sun_contact == (!skip && ref.sun_contact));
        JAGE_CHECK(s.sun_visibility == (!skip && ref.sun_visibility));
        if (skip) {
            JAGE_CHECK(s.sun_shadow_views_rendered == 0 && s.sun_shadow_views_cached == 0 && s.sun_shadow_views_moving == 0);
            JAGE_CHECK(s.sun_shadow_draws == 0 && s.vegetation_shadow_draws == 0);
        } else {
            JAGE_CHECK(s.sun_shadow_views_rendered + s.sun_shadow_views_cached > 0);
            if (fresh) JAGE_CHECK(s.sun_shadow_views_rendered > 0 && s.sun_shadow_views_cached == 0 && s.sun_shadow_draws > 0);
        }
    }
};

void straighten(ecs::World& world, rn::PortalScene& scene) {
    world.destroy(scene.panels[1]);
    auto* exit = world.get<jage::scene::Transform>(scene.portals[1]);
    exit->position = {0, 1.5f, 8};
    exit->rotation = rn::quat_from_euler_degrees(0, 0, 0);
}
}  // namespace

JAGE_TEST(portals, an_open_bend_stops_sun_but_never_the_camera_walk) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-hall", true);
    if (!jage::test::require_graphics_device(dev, "sun in a hall")) return;
    if (rn::refusal_test::skips(*dev, "culling.portals")) return;
    JAGE_CHECK(rn::OcclusionPortal{}.sunlight_passes && rn::OcclusionGraph::Portal{}.sunlight_passes);
    for (const auto* tier : {"low", "medium", "high"}) {
        Hall h;
        const bool ready = h.start(*dev, tier);
        JAGE_CHECK(ready);
        if (!ready) return;
        h.change([](ecs::World& w, rn::PortalScene& s) {
            w.get<rn::MeshRenderer>(s.props.front())->lod_bias = 1.0f;
        });
        h.frame(true);
        JAGE_CHECK(h.view.r->stats().portal_cells_visible == 1 && h.view.r->stats().portal_portals_open == 2);
        // A window behind the eye restores all sun passes even though the next cell is invisible.
        h.change([](ecs::World& w, rn::PortalScene& s) { w.get<rn::OcclusionPortal>(s.portals[0])->sunlight_passes = true; });
        h.frame(false, true);
        JAGE_CHECK(h.view.r->stats().portal_cells_visible == 1);
        h.change([](ecs::World& w, rn::PortalScene& s) {
            w.get<rn::OcclusionPortal>(s.portals[0])->sunlight_passes = false;
            rn::place_portal_scene_camera(w, s, 0, 2, 180);
        });
        h.frame(false);
        JAGE_CHECK(h.view.r->stats().portal_cells_visible == 2);
        h.change([](ecs::World& w, rn::PortalScene& s) {
            w.get<rn::OcclusionPortal>(s.portals[0])->open = false;
            w.get<jage::scene::Transform>(s.panels[0])->position = {0, 1.5f, 4.2f};
            rn::place_portal_scene_camera(w, s, 0, 3.75f, 0);
        });
        h.frame(false);
    }
}

JAGE_TEST(portals, reopening_draws_the_changed_casters_on_the_first_frame) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-door", true);
    if (!jage::test::require_graphics_device(dev, "sun at a door")) return;
    Hall h;
    const bool ready = h.start(*dev);
    JAGE_CHECK(ready);
    if (!ready) return;
    h.settings.contact_shadows_temporal = true;
    h.change(straighten);
    h.change([](ecs::World& w, rn::PortalScene& s) { w.get<rn::OcclusionPortal>(s.portals[0])->sunlight_passes = true; });
    h.frame(false, true);
    const auto first = h.pixels;
    const auto door = [&](bool open) {
        h.change([&](ecs::World& w, rn::PortalScene& s) {
            w.get<rn::OcclusionPortal>(s.portals[0])->open = open;
            w.get<jage::scene::Transform>(s.panels[0])->position = open ? jage::schema::Vec3{3, 1.5f, 7} : jage::schema::Vec3{0, 1.5f, 4.2f};
        });
        h.frame(!open, open);
    };
    door(false);
    JAGE_CHECK(pixels_apart(first, h.pixels) > 100);
    h.change([](ecs::World& w, rn::PortalScene& s) { w.get<jage::scene::Transform>(s.props.front())->position.x = -0.5f; });
    h.frame(true);
    door(true);
    JAGE_CHECK(pixels_apart(first, h.pixels) > 100);
    door(false);
}

JAGE_TEST(portals, split_views_take_their_own_walk_and_keep_local_contacts) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-cameras", true);
    if (!jage::test::require_graphics_device(dev, "two views of a hall")) return;
    Hall h;
    const bool ready = h.start(*dev);
    JAGE_CHECK(ready);
    if (!ready) return;
    h.settings.triangle_budget = 1'000'000;
    h.settings.local_visibility = true;
    h.change([](ecs::World& w, rn::PortalScene& s) {
        const auto lamp = w.create<jage::scene::Transform, rn::Light>();
        w.get<jage::scene::Transform>(lamp)->position = {0, 2.5f, 0};
        auto* light = w.get<rn::Light>(lamp);
        light->kind = rn::LightKind::Point;
        light->shadows = true;
        rn::set_reference_intensity(*light, 4);
        const auto other = w.create<jage::scene::Transform, rn::Camera>();
        w.get<jage::scene::Transform>(other)->position = {0, 1.6f, 5.5f};
        w.get<jage::scene::Transform>(other)->rotation = rn::quat_from_euler_degrees(0, -100, 0);  // off the first room's outer wall, which no portal shows
        *w.get<rn::Camera>(other) = *w.get_read<rn::Camera>(s.camera);
        w.get<rn::Camera>(other)->viewport = {0.5f, 0, 0.5f, 1};
        w.get<rn::Camera>(s.camera)->viewport = {0, 0, 0.5f, 1};
        w.get<rn::Camera>(s.camera)->priority = 1;
    });
    h.frame(true);
    JAGE_CHECK(h.view.r->stats().triangle_budget == h.settings.triangle_budget);
    JAGE_CHECK(h.view.r->stats().local_visibility == h.reference.r->stats().local_visibility);
    JAGE_CHECK(h.view.r->stats().contact_shadow_lights == 1);
    JAGE_CHECK(h.view.r->stats().cameras == 2);
    h.change([](ecs::World& w, rn::PortalScene& s) { w.get<rn::Camera>(s.camera)->priority = -1; });
    h.frame(false, true);
    JAGE_CHECK(h.view.r->stats().cameras == 2);
}

JAGE_TEST(portals, sunlight_check_finds_the_opening_when_the_bend_is_removed) {
    rn::SunArc arc;
    const std::string_view good[] = {"0", "10", "-5", "5"}, bad[] = {"0", "nan", "90", "91"};
    JAGE_CHECK(!rn::parse_sun_arc(bad, arc) && rn::parse_sun_arc(good, arc));
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-check", true);
    if (!jage::test::require_graphics_device(dev, "sun check")) return;
    const rn::FlightKey keys[] = {{0, 0, 1.6, 2, 0, 0}};
    for (const std::string_view kind : {"bend", "straight", "wall"}) {
        const rn::OcclusionCheckLoad load = [kind](rn::Renderer& r, ecs::World& w, rn::RenderSettings& s, std::string&) {
            rn::PortalScene scene;
            rn::build_sun_hall(r, w, scene);
            if (kind != "bend") straighten(w, scene);
            if (kind == "wall") w.destroy(scene.portals[0]);
            s = rn::test_scene_settings();
            return true;
        };
        std::vector<rn::OcclusionCheckState> states;
        std::string error;
        JAGE_CHECK(rn::occlusion_check(*dev, load, keys, 128, 72, states, error, kind == "wall" ? nullptr : &arc));
        JAGE_CHECK(!states.empty());
        if (states.empty()) return;
        const auto& leak = states.front().sun_leak;
        if (kind == "bend") JAGE_CHECK(leak.empty());
        else JAGE_CHECK(leak.contains("cell ") && leak.contains(kind == "wall" ? "wall " : "portal ") && leak.contains("direction ") && leak.contains("point "));
    }
}

JAGE_TEST(portals, old_portals_pass_sun_and_the_inspector_field_round_trips) {
    rn::link_renderer_components();
    const auto* type = jage::schema::find_type("OcclusionPortal");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    const auto field = std::find_if(type->fields.begin(), type->fields.end(), [](const auto& f) { return f.name == "sunlight_passes"; });
    JAGE_CHECK(field != type->fields.end() && field->inspector == "label=Sunlight passes");
    jage::core::json::Value old;
    jage::core::json::ParseError error;
    JAGE_CHECK(jage::core::json::parse(R"({"open":false})", old, error));
    rn::OcclusionPortal portal;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(jage::schema::from_json(*type, old, &portal, issues) && !portal.open && portal.sunlight_passes);
    portal.sunlight_passes = false;
    const auto saved = jage::schema::to_json(*type, &portal);
    rn::OcclusionPortal decoded;
    JAGE_CHECK(jage::schema::from_json(*type, saved, &decoded, issues) && !decoded.sunlight_passes);
}

JAGE_TEST(portals, a_draw_across_two_cells_or_in_none_prevents_a_skip_until_it_returns) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-unknown", true);
    if (!jage::test::require_graphics_device(dev, "uncertain cell")) return;
    Hall h;
    const bool ready = h.start(*dev);
    JAGE_CHECK(ready);
    if (!ready) return;
    for (const float z : {-1.0f, 4.0f, 12.0f, -1.0f}) {
        h.change([&](ecs::World& w, rn::PortalScene& s) { w.get<jage::scene::Transform>(s.props.front())->position.z = z; });
        h.frame(z < 0);
    }
    h.change([](ecs::World& w, rn::PortalScene& s) { w.set_enabled(s.portals.front(), false); });
    h.frame(false, true);
    h.change([](ecs::World& w, rn::PortalScene& s) { w.set_enabled(s.portals.front(), true); });
    h.frame(true);
}

JAGE_TEST(portals, streamed_doors_refresh_sun_without_replacing_cell_records) {
    const jage::test::QuietDevices quiet;
    auto dev = jage::test::try_create_native_device("sun-stream", true);
    if (!jage::test::require_graphics_device(dev, "streamed sunlight")) return;
    Hall h;
    const bool ready = h.start(*dev);
    JAGE_CHECK(ready);
    if (!ready) return;
    h.change([](ecs::World& w, rn::PortalScene& s) {
        for (const auto e : s.cells) w.destroy(e);
        for (const auto e : s.portals) w.destroy(e);
    });
    h.frame(false);
    rn::OcclusionGraph graph;
    graph.cells.push_back({1, {-4, 0, -4}, {4, 4, 4}});
    graph.cells.push_back({2, {-5, -1, 4}, {5, 5, 8}});
    rn::OcclusionGraph::Portal door;
    door.a = 0;
    door.b = 1;
    door.count = 4;
    door.points[0] = {-1, 0.25f, 4}; door.points[1] = {1, 0.25f, 4};
    door.points[2] = {1, 2.75f, 4}; door.points[3] = {-1, 2.75f, 4};
    graph.portals.push_back(door);
    door.a = 1;
    door.b = rn::OcclusionGraph::kOutside;
    for (auto& p : door.points) p.z = 8;
    graph.portals.push_back(door);
    h.view.r->set_occlusion_graph(h.view.world, graph);
    h.frame(false);
    JAGE_CHECK(h.view.r->set_portal_open(h.view.world, 1, false));
    h.frame(true);
    JAGE_CHECK(h.view.r->set_portal_open(h.view.world, 1, true));
    h.frame(false, true);
    graph.portals[0].sunlight_passes = false;
    h.view.r->set_occlusion_graph(h.view.world, graph);
    h.frame(true);
}
