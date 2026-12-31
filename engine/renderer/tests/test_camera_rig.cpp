#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/character/camera.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sequencer/camera.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace c = jage::character;
namespace e = jage::ecs;
namespace p = jage::physics;
namespace r = jage::renderer;
namespace s = jage::scene;
namespace q = jage::sequencer;

JAGE_TEST(camera_rig, wall_confiner_and_group_frames_match_the_authored_view) {
    auto device = jage::test::try_create_native_device("camera-rig-reference", true);
    if (!jage::test::require_graphics_device(device, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    r::Renderer renderer(*device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) return;
    e::World world;
    r::TestScene scene;
    JAGE_CHECK(r::build_test_scene(renderer, world, scene, error));
    if (!error.empty()) return;
    JAGE_CHECK(scene.entities.size() > 8);
    if (scene.entities.size() <= 8) return;
    p::link_physics_components();
    const auto target = world.create<s::Transform>();
    const auto camera = world.create<s::Transform, q::VirtualCamera, c::CameraRig>();
    world.get<s::Transform>(camera)->position = {0, 2.2f, 6.5f};
    auto* rig = world.get<c::CameraRig>(camera);
    rig->target = {target.id()};
    rig->composer = c::CameraComposer::Fixed;
    const auto wall = world.create<s::Transform, p::Collider>();
    world.get<s::Transform>(wall)->position = {0, 1, 3.2f};
    world.get<p::Collider>(wall)->size = {8, 8, 0.3f};
    const auto volume = world.create<s::Transform, c::CameraBounds>();
    world.get<c::CameraBounds>(volume)->min = {-4, -4, -4};
    world.get<c::CameraBounds>(volume)->max = {4, 4, 3};
    (void)s::TransformSystem{}.update(world);
    p::sync(world);
    auto& stage = q::Stage::of(world);
    stage.advance(0, 0);
    renderer.set_presentation_source([](const e::World& current) {
        r::Renderer::PresentedFrame frame;
        frame.view = [](const e::World& selected, const r::ExtractedCamera& base, float aspect, bool output, bool consume) {
            const auto* active = q::Stage::find(selected);
            return active ? active->view(base, aspect, output, consume) : r::ViewOverride{};
        };
        (void)current;
        return frame;
    });
    const auto settings = r::test_scene_settings();
    const auto backend = device->capabilities().backend;
    const auto check_frame = [&](const char* name) {
        std::vector<std::uint8_t> pixels;
        JAGE_CHECK(renderer.render_to_image(world, settings, pixels, error) && !pixels.empty());
        if (!error.empty() || pixels.empty() || backend != jage::rhi::Backend::Metal) return;
        const std::string file = std::string(JAGE_RENDERER_REFS) + "/camera-rig-" + name + ".rgba";
        std::vector<std::uint8_t> expected;
        if (jage::test::load_reference(file, pixels, expected, true)) {
            const auto difference = jage::rhi::compare_reference(pixels, expected, 4);
            if (difference) std::printf("    %s: %zu bytes beyond four levels\n", name, difference);
            JAGE_CHECK(difference == 0);
        }
    };
    world.add(camera, e::type_id<c::CameraDeoccluder>());
    check_frame("wall");
    world.remove(camera, e::type_id<c::CameraDeoccluder>());
    world.add(camera, e::type_id<c::CameraConfiner>());
    world.get<c::CameraConfiner>(camera)->volume = {volume.id()};
    check_frame("confiner");
    world.remove(camera, e::type_id<c::CameraConfiner>());
    world.add(camera, e::type_id<c::CameraGroup>());
    world.get<c::CameraGroup>(camera)->members = {{{scene.entities[1].id()}, 0.5f},
                                                   {{scene.entities[8].id()}, 0.5f}};
    check_frame("group");
    p::release(world);
}

}  // namespace
