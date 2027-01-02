#include <cmath>
#include <cstdio>

#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/world_street.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/world_bench.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace {
using namespace jage;
namespace rn = renderer;
namespace b = scripting::bindings;

void desk(test::Street& stage) {
    const auto wood = stage.paint(0.39f, 0.18f, 0.065f), dark = stage.paint(0.018f, 0.026f, 0.03f);
    const auto metal = stage.paint(0.11f, 0.16f, 0.17f), brass = stage.paint(0.88f, 0.52f, 0.12f);
    const auto keys = stage.paint(0.37f, 0.42f, 0.39f), edge = stage.paint(0.10f, 0.045f, 0.024f);
    for (float x : {-1.66f, 0.37f}) for (float z : {-6.62f, -5.96f})
        stage.block(edge, {x, 0.42f, z}, {0.09f, 0.84f, 0.09f});
    stage.block(edge, {-0.65f, 0.80f, -6.29f}, {2.28f, 0.08f, 0.86f});
    for (int i = 0; i < 6; ++i)
        stage.block(wood, {-0.65f, 0.865f, -6.69f + static_cast<float>(i)*0.16f}, {2.34f, 0.05f, 0.158f});
    stage.block(metal, {-0.65f, 0.91f, -6.38f}, {0.55f, 0.04f, 0.29f});
    stage.block(dark, {-0.65f, 1.15f, -6.42f}, {0.14f, 0.5f, 0.085f});
    stage.block(metal, {-0.65f, 1.43f, -6.38f}, {1.56f, 0.90f, 0.10f});
    stage.block(brass, {-0.65f, 1.43f, -6.326f}, {1.528f, 0.87f, 0.012f});
    stage.block(dark, {-0.65f, 1.43f, -6.314f}, {1.516f, 0.858f, 0.017f});
    stage.block(brass, {-0.009f, 1.015f, -6.304f}, {0.047f, 0.007f, 0.005f});
    stage.block(dark, {-0.65f, 0.902f, -5.99f}, {0.54f, 0.024f, 0.19f});
    for (int j = 0; j < 5; ++j) for (int i = 0; i < 15; ++i) {
        if (j == 4 && i > 3 && i < 11) continue;
        stage.block(i == 14 && j == 2 ? brass : keys, {-0.888f + static_cast<float>(i)*0.034f, 0.918f, -6.056f + static_cast<float>(j)*0.033f}, {0.03f, 0.012f, 0.029f});
    }
    stage.block(keys, {-0.65f, 0.918f, -5.924f}, {0.234f, 0.012f, 0.029f});
    stage.block(metal, {-0.18f, 0.895f, -6.02f}, {0.28f, 0.01f, 0.28f});
    stage.block(dark, {-0.18f, 0.915f, -6.02f}, {0.086f, 0.057f, 0.14f}, 0, true);
}

JAGE_TEST(world_panel, a_riverside_monitor_shows_the_first_and_the_next_camera_picture) {
    ui::link_ui_components();
    auto device = test::try_create_native_device("world-screen", true);
    if (!test::require_graphics_device(device, "world screen")) return;
    jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    std::string error, dir;
    (void)platform::get_env("JAGE_WORLD_PANEL_PICTURES", dir);
    const std::uint32_t width = dir.empty() ? 960 : 1920, height = width * 9 / 16;
    JAGE_CHECK(renderer.init(error));
    b::reset();
    b::bind_renderer(&renderer, device.get());
    b::set_ui_glyph_clock(false);
    ecs::World world;
    rn::AaScene street;
    rn::AaSceneOptions options;
    options.mover = options.foliage = options.wires = false;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Flight, options, width, height, street, error));
    test::Street stage{renderer, world};
    const auto sign = stage.sign();
    world.get<ui::WorldText>(sign)->enabled = false;
    desk(stage);
    test::pedestrian(stage, "Ada", 1.24f, -7.12f, -0.46f, {0.022f, 0.28f, 0.31f}, {0.57f, 0.30f, 0.16f}, 1);
    test::pedestrian(stage, "Kim", -0.65f, -14.5f, 0.45f, {0.73f, 0.11f, 0.035f}, {0.42f, 0.19f, 0.08f}, 2);
    test::pedestrian(stage, "Sam", 0.70f, -14.8f, -0.58f, {0.02f, 0.19f, 0.56f}, {0.65f, 0.35f, 0.19f}, 0);
    const auto& api = scripting::api();
    const auto feed = api.render_texture_create("road", 4, 1024, 576);
    const auto camera = world.create<scene::Transform, rn::Camera>();
    auto& view = *world.get<rn::Camera>(camera);
    view = *world.get<rn::Camera>(street.camera);
    view.target_texture.id = feed;
    view.layers = 1;
    view.fov = 46;
    auto& remote = *world.get<scene::Transform>(camera);
    remote.position = {1.65f, 2.65f, -10.5f};
    remote.rotation = {-0.186f, 0.176f, 0.03395f, 0.9657f};
    auto& eye = *world.get<scene::Transform>(street.camera);
    eye.position = {0, 1.58f, -4.5f};
    eye.rotation = {-0.095f, 0, 0, 0.995477f};
    auto settings = rn::aa_scene_settings(width, height);
    settings.msaa = 4;
    settings.shadows = true;
    b::set_render_settings(settings);
    ecs::Query suns(world, ecs::QueryDesc{{ecs::type_id<rn::Light>()}, {}, {}, {}, false});
    for (auto& chunk : suns.chunks()) for (auto e : chunk.entities()) world.get<rn::Light>(e)->shadows = true;
    const auto monitor = world.create<scene::Transform, ui::WorldPanel>();
    world.get<scene::Transform>(monitor)->position = {-0.65f, 1.43f, -6.302f};
    auto& panel = *world.get<ui::WorldPanel>(monitor);
    panel.size = {1.44f, 0.81f};
    panel.layers = 2;
    panel.pixels_per_metre = 800;
    const auto document = b::ui_document_of(world, monitor);
    const std::string markup = R"(<UI>
        <Image name="feed" style="position: absolute; width: 1152px; height: 648px; left: 0; top: 0"/>
        <Label text="  LIVE    /    RIVER WALK" style="position: absolute; top: 26px; left: 26px; width: 376px; height: 52px; font-size: 30px; background-color: #12363b; color: #e9fff7"/>
        <VisualElement style="position: absolute; left: 0; top: 548px; width: 1152px; height: 100px; background-color: #0e292f"/>
        <Label text="Promenade    /    02" style="position: absolute; top: 573px; left: 36px; width: 580px; height: 60px; font-size: 39px; color: #f0fff9"/>
        <Button name="next" text="Next camera  &gt;" style="position: absolute; left: 800px; top: 564px; width: 314px; height: 66px; font-size: 33px; color: #132d36; background-color: #ffce61"/>
    </UI>)";
    JAGE_CHECK(document && api.ui_document_load(document, markup.data(), static_cast<std::uint32_t>(markup.size())));
    std::uint64_t image = 0;
    JAGE_CHECK(api.ui_element_query(api.ui_document_root(document), "#feed", 5, &image, 1) == 1);
    api.ui_element_set_image(image, feed);
    std::vector<std::uint8_t> pixels;
    world.advance_tick();
    JAGE_CHECK(api.camera_render(scripting::handle(world), camera.id()));
    const auto draw = [&] {
        world.advance_tick();
        b::ui_scene_panels(renderer, world, settings);
        JAGE_CHECK(b::ui_targets_submitted() != 0);
        const bool ok = renderer.render_to_image(world, settings, pixels, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && renderer.procedural_draws() > 0);
    };
    draw();
    const auto first = pixels;
    if (!dir.empty() && !first.empty()) JAGE_CHECK(rn::write_aa_frame(dir, "wall-screen", width, height, first, error));
    auto* button = b::ui_document(document)->find("next");
    JAGE_CHECK(button != nullptr);
    if (button) button->on_click = [&](ui::Element&) { world.get<scene::Transform>(camera)->position.x = -1; };
    const float ray[] = {-0.18f, 1.09f, -4.5f, 0, 0, -1};
    JAGE_CHECK(api.ui_panel_pointer(scripting::handle(world), ray, 1, 16, 0));
    JAGE_CHECK(api.ui_panel_pointer(scripting::handle(world), ray, 2, 16, 0));
    JAGE_CHECK(world.get<scene::Transform>(camera)->position.x == -1);
    world.advance_tick();
    JAGE_CHECK(api.camera_render(scripting::handle(world), camera.id()));
    draw();
    std::size_t changed = 0, lit = 0;
    if (!first.empty() && pixels.size() == first.size()) for (std::size_t i = 0; i < first.size(); i += 4) {
        const auto delta = std::abs(static_cast<int>(first[i]) - pixels[i]) + std::abs(static_cast<int>(first[i + 1]) - pixels[i + 1]);
        if (delta > 36) { ++changed; if (first[i + 1] > 45) ++lit; }
    }
    std::printf("    Changed camera pixels %zu, lit on the first frame %zu\n", changed, lit);
    JAGE_CHECK(changed > width * height / 30 && lit > changed / 3);
    b::bind_renderer(nullptr, nullptr);
    b::reset();
}

JAGE_TEST(world_panel, the_world_bench_counts_the_draws_and_only_the_changed_panels) {
    core::json::Value report;
    std::string error;
    const std::string_view bad[]{"--panels", "1", "--animated", "2"};
    JAGE_CHECK(ui::world_bench(bad, report, error) == 2 && error.find("animate") != error.npos);
    auto device = test::try_create_native_device("world-bench", true);
    if (!test::require_graphics_device(device, "world bench")) return;
    device.reset();
    const std::string_view args[]{"--labels", "10", "--texts", "10", "--panels", "2", "--animated", "1", "--platform-family", "mobile", "--frames", "4", "--json"};
    const int rc = ui::world_bench(args, report, error);
    if (rc) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(rc == 0);
    if (rc) return;
    std::puts(core::json::write_line(report).c_str());
    const auto median = [&](const char* key) { return report.find(key)->find("median")->as_double(); };
    JAGE_CHECK(report.find("tier")->as_string() == "low" && report.find("frames")->as_int() == 4);
    JAGE_CHECK(median("panel_paints") == 1 && report.find("panel_paints")->find("max")->as_int() == 1);
    JAGE_CHECK(median("scene_draws") == 12 && median("label_draws") == 1 && median("label_glyphs") >= 120);
    JAGE_CHECK(median("shown") > 0 && median("rays") == 4);
    JAGE_CHECK(report.find("label_bytes")->as_int() > 0 && report.find("label_text_bytes")->as_int() > 0);
    JAGE_CHECK(report.find("panel_bytes")->as_int() == 2 * 256 * 128 * 8 && report.find("glyph_bytes")->as_int() > 0);
    for (const auto* key : {"ui.world.labels.sync", "ui.world.labels.paint", "ui.world.text", "ui.world.text.collect", "ui.world.panels", "ui.world.panels.collect"})
        JAGE_CHECK(report.find("zones_ms")->find(key));
}
}  // namespace
