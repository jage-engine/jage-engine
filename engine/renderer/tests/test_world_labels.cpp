#include <array>
#include <cmath>
#include <cstdio>

#include "jage/physics/physics.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/world.hpp"

namespace {
using namespace jage;
namespace rn = renderer;

struct View {
    ecs::World world;
    ui::Document doc;
    rn::RenderSettings settings;
    rn::ExtractedCamera camera;
    ui::LabelLayer layer;

    View() : layer(world, doc) {
        ui::link_ui_components();
        doc.set_size(800, 600);
        doc.set_pixel_grid(1);
        camera.valid = true;
        camera.camera.orthographic = true;
        camera.camera.ortho_size = 3;
    }
    ecs::Entity add(float x, float depth) {
        const auto e = world.create<scene::Transform, ui::WorldLabel>();
        world.get<scene::Transform>(e)->position = {x, 0, -depth};
        world.get<ui::WorldLabel>(e)->text = schema::intern("Rowan");
        return e;
    }
    ui::WorldLabelState read(ecs::Entity e) {
        ui::WorldLabelState s;
        JAGE_CHECK(layer.state(e, s));
        return s;
    }
    void step() { layer.update_labels(camera, settings, 1.0f / 60); }
};

JAGE_TEST(world_labels, labels_follow_their_anchor_in_the_same_frame) {
    View v;
    const auto e = v.add(0, 3);
    v.step();
    const auto first = v.read(e);
    std::printf("    first plate %.1f,%.1f at %.1f m, opacity %.2f, %u candidates\n", static_cast<double>(first.x), static_cast<double>(first.y), static_cast<double>(first.distance), static_cast<double>(first.opacity), v.layer.stats().candidates);
    JAGE_CHECK(first.shown && first.distance == 3 && first.opacity == 1);
    v.world.get<scene::Transform>(e)->position.x = 1;
    v.step();
    JAGE_CHECK(v.read(e).x == first.x + 100);
    v.layer.set_text(e, "A longer name");
    v.step();
    JAGE_CHECK(v.layer.element(e) && v.layer.element(e)->text() == "A longer name");
    auto& label = *v.world.get<ui::WorldLabel>(e);
    label.fade_distance = 2;
    label.max_distance = 4;
    v.world.get<scene::Transform>(e)->position.x = 0;
    v.step();
    JAGE_CHECK(v.read(e).opacity == 0.5f);
    label.max_distance = 3;
    v.step();
    JAGE_CHECK(!v.read(e).shown);
    label.max_distance = 0;
    label.fade_distance = 0;
    v.world.get<scene::Transform>(e)->position = {2, 0, 1};
    v.step();
    JAGE_CHECK(!v.read(e).shown);
    label.edge = ui::LabelEdge::Clamp;
    v.camera.camera.history_epoch++;
    v.step();
    const auto edge = v.read(e);
    const auto* element = v.layer.element(e);
    JAGE_CHECK(edge.shown && edge.clamped && element && std::abs(edge.x + element->box().rect.width - v.doc.width()) < 0.51f);
    v.camera.valid = false;
    v.step();
    JAGE_CHECK(!v.read(e).shown);
    v.world.destroy(e);
    v.step();
    JAGE_CHECK(!v.layer.element(e));
}

JAGE_TEST(world_labels, a_camera_crossing_a_crowd_never_draws_one_plate_over_another) {
    for (unsigned seed = 1; seed <= 32; ++seed) {
        View v;
        v.camera.camera.orthographic = false;
        std::array<ecs::Entity, 40> crowd{};
        unsigned value = seed;
        const auto next = [&]() { value = value * 1664525u + 1013904223u; return value >> 16; };
        for (auto& e : crowd) {
            const float x = static_cast<float>(next() % 600) / 100 - 3;
            e = v.add(x, 2 + static_cast<float>(next() % 1000) / 100);
            auto& label = *v.world.get<ui::WorldLabel>(e);
            label.moves = 4;
            label.priority = static_cast<std::uint8_t>(next() % 3);
            label.side = ui::LabelSide::AboveThenBelow;
            if (next() & 1u) label.edge = ui::LabelEdge::Clamp;
        }
        std::array<ui::Rect, 40> rects{};
        for (int frame = 0; frame < 120; ++frame) {
            v.camera.world.m[12] = static_cast<float>(frame - 60) / 30;
            v.step();
            std::size_t n = 0;
            for (auto e : crowd) {
                const auto state = v.read(e);
                if (!state.shown) continue;
                const auto r = v.layer.element(e)->box().world;
                JAGE_CHECK(r.width > 0 && r.height > 0);
                for (std::size_t i = 0; i < n; ++i) {
                    const auto& a = rects[i];
                    JAGE_CHECK(r.x >= a.x + a.width || a.x >= r.x + r.width || r.y >= a.y + a.height || a.y >= r.y + r.height);
                }
                rects[n++] = r;
            }
            JAGE_CHECK(n > 1 && n == v.layer.stats().shown);
        }
    }
}

JAGE_TEST(world_labels, the_label_budget_drops_the_lowest_priority_and_rays_rotate_through_the_rest) {
    View v;
    physics::link_physics_components();
    const auto wall = v.world.create<scene::Transform, physics::Collider>();
    v.world.get<scene::Transform>(wall)->position = {0, 0, -2};
    v.world.get<physics::Collider>(wall)->size = {6, 3, 0.3f};
    physics::sync(v.world);
    const auto a = v.add(-2, 4), b = v.add(2, 4), c = v.add(0, 3);
    v.world.get<ui::WorldLabel>(a)->occlusion = ui::LabelOcclusion::Fade;
    v.world.get<ui::WorldLabel>(a)->occluded_opacity = 0.25f;
    v.world.get<ui::WorldLabel>(b)->occlusion = ui::LabelOcclusion::Hide;
    v.world.get<ui::WorldLabel>(c)->priority = 240;
    v.settings.world_label_budget = 2;
    v.settings.world_occlusion_rays = 1;
    v.step();
    JAGE_CHECK(v.layer.stats().rays == 1 && v.layer.stats().occluded == 1 && v.read(c).blocked);
    v.step();
    JAGE_CHECK(v.layer.stats().rays == 1 && v.layer.stats().occluded == 2);
    for (int i = 0; i < 30; ++i) v.step();
    JAGE_CHECK(v.read(a).opacity == 0.25f && !v.read(b).shown);
    v.world.get<ui::WorldLabel>(a)->occlusion_layers = 0;
    v.world.get<ui::WorldLabel>(b)->occlusion_layers = 0;
    for (int i = 0; i < 50; ++i) v.step();
    JAGE_CHECK(v.read(a).opacity == 1 && v.read(b).shown && !v.read(b).occluded);
    v.settings.world_label_budget = 0;
    v.step();
    JAGE_CHECK(v.layer.stats().rays == 0 && v.layer.stats().shown == 0);
}

JAGE_TEST(world_labels, camera_override_handles_and_steady_frames) {
    View v;
    const auto a = v.world.create<scene::Transform, rn::Camera>();
    const auto b = v.world.create<scene::Transform, rn::Camera>();
    v.world.get<rn::Camera>(a)->priority = 1;
    ecs::Query cameras(v.world, ecs::QueryDesc{{ecs::type_id<rn::Camera>()}, {}, {}, {}, false});
    const auto camera = [&]() { return rn::Renderer::upcoming_camera(v.world, v.settings, cameras); };
    JAGE_CHECK(camera().entity == a.id());
    v.settings.frame_camera = b.id();
    JAGE_CHECK(camera().entity == b.id());
    auto& marker = v.doc.root().add(ui::make_element("Label"));
    marker.set_text("Gate");
    const double position[] = {0, 0, -8};
    const auto h = v.layer.attach(marker, position, {});
    for (int i = 0; i < 1000; ++i) (void)v.add(static_cast<float>(i % 40) / 5 - 4, 5 + static_cast<float>(i / 40));
    const auto frame = [&] { v.layer.update_labels(camera(), v.settings, 1.0f / 60); };
    for (int i = 0; i < 5; ++i) frame();
    test_alloc::start();
    for (int i = 0; i < 300; ++i) frame();
    const auto cost = test_alloc::stop();
    std::printf("    %u labels in 300 frames: %llu allocations\n", v.layer.stats().labels, static_cast<unsigned long long>(cost.thread_count));
    JAGE_CHECK(cost.thread_count == 0 && v.layer.stats().labels == 1001);
    ui::WorldLabelState s;
    JAGE_CHECK(v.layer.state(h, s) && s.distance == 8);
    v.layer.detach(h);
    JAGE_CHECK(!v.layer.state(h, s));
    const auto h2 = v.layer.attach(marker, a, {});
    JAGE_CHECK(v.layer.state(h2, s) && !v.layer.state(h, s));
    v.doc.root().remove(&marker);
    JAGE_CHECK(!v.layer.state(h2, s));
}

JAGE_TEST(world_labels, a_floating_origin_move_keeps_the_point_at_the_same_pixel_and_a_hud_element_keeps_it_clear) {
    View v;
    const auto origin = v.world.create<scene::SceneOrigin>();
    v.world.get<scene::SceneOrigin>(origin)->space = scene::WorldSpace::Flat;
    auto& marker = v.doc.root().add(ui::make_element("Label"));
    marker.set_inline_style("position: absolute; width: 70px; height: 24px");
    marker.set_text("Gate");
    const double position[] = {1, 0, -6};
    const auto h = v.layer.attach(marker, position, {});
    v.step();
    ui::WorldLabelState a, b;
    JAGE_CHECK(v.layer.state(h, a) && a.shown);
    v.world.get<scene::SceneOrigin>(origin)->ecef.x = 100;
    v.camera.world.m[12] = -100;
    v.step();
    JAGE_CHECK(v.layer.state(h, b) && b.shown && a.x == b.x && a.y == b.y);
    auto& block = v.doc.root().add(ui::make_element("VisualElement"));
    block.set_inline_style("position: absolute; width: 100%; height: 100%");
    const auto id = v.layer.keep_out(block);
    v.layer.settle();
    v.step();
    JAGE_CHECK(v.layer.state(h, b) && !b.shown && b.blocked);
    v.layer.remove_keep_out(id);
    v.layer.settle();
    v.step();
    JAGE_CHECK(v.layer.state(h, b) && b.shown);
}
}  // namespace
