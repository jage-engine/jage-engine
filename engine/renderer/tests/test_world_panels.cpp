#include <cmath>

#include "jage/physics/physics.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/world_panels.hpp"

namespace {
using namespace jage;

struct Screens {
    ecs::World world;
    ui::PanelView view{world};
    renderer::ExtractedCamera camera;
    ui::WorldPanelHit hit;
    Screens() {
        ui::link_ui_components();
        physics::link_physics_components();
        camera.valid = true;
    }
    ecs::Entity add(float z) {
        const auto e = world.create<scene::Transform, ui::WorldPanel>();
        world.get<scene::Transform>(e)->position = {0, 0, z};
        return e;
    }
    bool pick(renderer::Ray ray = {}, float reach = 0) {
        view.gather_panels(camera);
        return ui::pick_world_panel(world, view.surfaces(), ray, reach, hit);
    }
};

JAGE_TEST(world_panels, an_oversize_document_names_the_panel_and_the_field) {
    ui::link_ui_components();
    namespace j = core::json;
    scene::Document scene;
    auto& board = scene.create("Board", {});
    board.components["WorldPanel"] = j::Value(j::Object{{"size", j::Value(j::Array{j::Value(9), j::Value(0.5)})}});
    std::vector<jage::scene::Issue> issues;
    scene.validate(issues);
    bool found = false;
    for (const auto& issue : issues)
        if (issue.entity == "Board" && issue.component == "WorldPanel" && issue.field == "size" && issue.message.contains("4096")) found = true;
    JAGE_CHECK(found);
}

JAGE_TEST(world_panels, a_press_reaches_the_nearest_surface_unless_a_wall_stops_it) {
    Screens s;
    const auto back = s.add(-6), front = s.add(-3);
    JAGE_CHECK(s.pick({{0.25f, 0.125f, 0}, {0, 0, -4}}));
    JAGE_CHECK(s.hit.entity == front && s.hit.distance == 3 && s.hit.x == 384 && s.hit.y == 64 && s.hit.point.z == -3);
    JAGE_CHECK(!s.pick({}, 2.99f));
    auto& p = *s.world.get<ui::WorldPanel>(front);
    p.interact_distance = 2;
    JAGE_CHECK(s.pick() && s.hit.entity == back);
    p.interact_distance = 0;
    p.interactive = false;
    JAGE_CHECK(s.pick() && s.hit.entity == back);
    p.interactive = true;
    const auto wall = s.world.create<scene::Transform, physics::Collider>();
    s.world.get<scene::Transform>(wall)->position = {0, 0, -2};
    s.world.get<physics::Collider>(wall)->size = {6, 3, 0.3f};
    physics::sync(s.world);
    JAGE_CHECK(!s.pick() && s.hit.blocked && s.hit.entity == front);
    s.world.get<ui::WorldPanel>(front)->blocking_layers = 0;
    JAGE_CHECK(s.pick() && s.hit.entity == front && !s.hit.blocked);
    s.world.get<ui::WorldPanel>(front)->blocking_layers = 0xffff;
    s.world.get<ui::WorldPanel>(front)->line_of_sight = false;
    JAGE_CHECK(s.pick() && s.hit.entity == front);
}

JAGE_TEST(world_panels, an_outside_drag_projects_to_the_same_plane_but_cannot_start_there) {
    Screens s;
    const auto e = s.add(-4);
    s.world.get<scene::Transform>(e)->scale = {2, 0.5f, 1};
    auto& panel = *s.world.get<ui::WorldPanel>(e);
    panel.pivot = {0.25f, 0.75f};
    const renderer::Ray drag{{2, -0.25f, 0}, {0, 0, -1}};
    JAGE_CHECK(!s.pick(drag));
    const auto* screen = s.view.find(e);
    JAGE_CHECK(screen);
    if (!screen) return;
    JAGE_CHECK(ui::project_on_world_panel(*screen, drag, s.hit));
    JAGE_CHECK(s.hit.x == 640 && s.hit.y == 448);
    JAGE_CHECK(!ui::project_on_world_panel(*screen, {{}, {1, 0, 0}}, s.hit));
    const renderer::Ray behind{{0, 0, -5}, {0, 0, 1}};
    JAGE_CHECK(!s.pick(behind));
    panel.double_sided = true;
    JAGE_CHECK(s.pick(behind) && s.hit.x == 128 && s.hit.y == 192);
    panel.max_distance = 3;
    JAGE_CHECK(!s.pick() && s.view.surfaces().empty());
    panel.max_distance = 4;
    panel.layers = 0;
    JAGE_CHECK(!s.pick());
    panel.layers = 1;
    s.world.set_enabled(e, false);
    JAGE_CHECK(!s.pick());
}

JAGE_TEST(world_panels, a_billboard_turns_to_the_drawing_camera_and_layout_is_independent_of_pixel_density) {
    Screens s;
    const auto e = s.add(-4);
    auto& p = *s.world.get<ui::WorldPanel>(e);
    p.size = {2, 1};
    p.facing = ui::WorldFacing::BillboardUp;
    s.camera.world = scene::Mat4::translation(4, 0, -4);
    const renderer::Ray side{{4, 0.25f, -4.5f}, {-1, 0, 0}};
    JAGE_CHECK(s.pick(side) && s.hit.x == 768 && s.hit.y == 128);
    p.facing = ui::WorldFacing::Fixed;
    JAGE_CHECK(!s.pick(side));
    p.pixels_per_metre = 2048;
    JAGE_CHECK(s.pick() && s.hit.x == 2048 && s.hit.y == 1024);
    p.size.x = 2.1f;
    JAGE_CHECK(!s.pick());
    p.size.x = 0;
    JAGE_CHECK(!s.pick());
}

JAGE_TEST(world_panels, a_warm_pick_and_update_do_not_allocate) {
    Screens s;
    const auto e = s.add(-4);
    s.world.get<ui::WorldPanel>(e)->line_of_sight = false;
    for (int i = 0; i < 10; ++i) JAGE_CHECK(s.pick());
    test_alloc::start();
    int hits = 0;
    for (int i = 0; i < 600; ++i) if (s.pick()) ++hits;
    const auto cost = test_alloc::stop();
    JAGE_CHECK(cost.thread_count == 0 && hits == 600);
}
}  // namespace
