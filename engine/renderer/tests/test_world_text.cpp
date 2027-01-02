#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/test/project.hpp"
#include "jage/test/reference.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/world_street.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/world.hpp"

namespace {
using namespace jage;
namespace rn = jage::renderer;

struct Assets {
    ui::WorldFonts fonts;
    static inline Assets* current = nullptr;
    Assets() { current = this; }
    ~Assets() { current = nullptr; }
    static ui::WorldFonts get(rn::Renderer&, bool) { return current->fonts; }
    bool load(rhi::Device& device, float size, std::string& error) {
        fonts.fonts = std::make_shared<ui::FontSet>();
        fonts.pages = std::make_shared<ui::DeviceTextures>(device);
        if (!ui::load_default_fonts(*fonts.fonts, error, {}, nullptr, size)) return false;
        ui::add_noto_sc_latin_scripts(*fonts.fonts);
        return true;
    }
};

JAGE_TEST(world_text, the_screen_and_the_sign_place_each_letter_at_the_same_point) {
    ui::FontSet fonts;
    std::string error;
    JAGE_CHECK(ui::load_default_fonts(fonts, error));
    ui::add_noto_sc_latin_scripts(fonts);
    ui::WorldText sign;
    sign.size = 0.25f;
    const auto compare = [&](std::string_view text, float width) {
        ui::TextStyle screen;
        screen.align = ui::TextAlign::Center;
        screen.font_size = 64;
        screen.max_width = width;
        sign.wrap_width = width / 256;
        auto a = ui::layout_text(text, screen, fonts);
        fonts.settle();
        JAGE_CHECK(ui::fill_pending(a, fonts));
        std::erase_if(a.glyphs, [](const ui::GlyphQuad& g) { return g.w == 0 || g.h == 0; });
        const auto b = ui::layout_text(text, ui::world_text_style(sign), fonts);
        JAGE_CHECK(!a.glyphs.empty() && a.glyphs.size() == b.glyphs.size());
        for (std::size_t i = 0; i < std::min(a.glyphs.size(), b.glyphs.size()); ++i) {
            const auto& g = a.glyphs[i];
            const auto& h = b.glyphs[i];
            JAGE_CHECK(g.pen_x == h.pen_x && g.base_y == h.base_y && g.face == h.face && g.glyph == h.glyph);
        }
        const auto size = ui::measure_world_text(sign, text, fonts);
        JAGE_CHECK(size.y * 256 == a.height && size.x * 256 == (width > 0 ? width : a.width));
        if (width > 0) JAGE_CHECK(a.lines.size() > 1);
    };
    compare("AV To WA", 0);
    compare("باب السوق", 0);
    compare("North trail past the mill and over the bridge", 320);
}

JAGE_TEST(world_text, the_project_sets_the_page_density_and_the_tier_sets_the_last_visible_size) {
    using core::json::Object;
    using core::json::Value;
    std::vector<std::string> issues;
    const auto size = [&](int n) {
        return ui::project_sdf_size(Value(Object{{"world", Value(Object{{"sdf_pixel_size", Value(n)}})}}), issues);
    };
    JAGE_CHECK(size(32) == 32 && size(48) == 48 && size(64) == 64 && issues.empty());
    JAGE_CHECK(size(0) == 0 && issues.size() == 1);
    rn::QualityRequest q;
    for (const std::string_view tier : {"low", "deck", "medium", "high"}) {
        q.tier = tier;
        const auto r = rn::resolve_quality(q);
        JAGE_CHECK(r.issues.empty() && r.settings.world_text_min_pixels == (tier == "high" ? 6 : tier == "medium" ? 8 : 12));
    }
}

using test::Street;
using test::pedestrian;

JAGE_TEST(world_text, a_sign_on_the_street_respects_depth_and_standing_text_allocates_nothing) {
    ui::link_ui_components();
    auto device = test::try_create_native_device("world-text", true);
    if (!test::require_graphics_device(device, "world text")) return;
    jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    std::string error, dir;
    (void)platform::get_env("JAGE_WORLD_TEXT_PICTURES", dir);
    const std::uint32_t width = dir.empty() ? 640 : 1920, height = width * 9 / 16;
    JAGE_CHECK(renderer.init(error));
    ecs::World world;
    rn::AaScene street;
    rn::AaSceneOptions options;
    options.mover = false;
    options.foliage = false;
    options.wires = false;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Flight, options, width, height, street, error));
    JAGE_CHECK(street.lines.empty());
    Street stage{renderer, world};
    const ecs::Entity sign = stage.sign();
    auto& eye = *world.get<scene::Transform>(street.camera);
    eye.position = {-1.48f, 1.6f, 0};
    eye.rotation = {};
    auto settings = rn::aa_scene_settings(width, height);
    settings.msaa = 4;
    settings.shadows = true;
    ecs::Query suns(world, ecs::QueryDesc{{ecs::type_id<rn::Light>()}, {}, {}, {}, false});
    for (auto& chunk : suns.chunks()) for (auto e : chunk.entities()) world.get<rn::Light>(e)->shadows = true;
    Assets assets;
    JAGE_CHECK(assets.load(*device, 48, error));
    auto source = ui::world_text_source(renderer, &Assets::get);
    renderer.add_procedural_source(source.get());
    std::vector<std::uint8_t> image;
    const auto draw = [&](std::string_view name) {
        world.advance_tick();
        const bool ok = renderer.render_to_image(world, settings, image, error);
        JAGE_CHECK(ok && image.size() == static_cast<std::size_t>(width) * height * 4);
        if (!ok) std::printf("    %s\n", error.c_str());
        if (!ok || image.empty()) return;
        if (!dir.empty() && !name.empty()) JAGE_CHECK(rn::write_aa_frame(dir, std::string(name), width, height, image, error));
    };
    draw("sign");
    JAGE_CHECK(renderer.procedural_draws() == 1);
    const auto visible = image;
    const auto with_sign = renderer.stats().draws;
    world.get<ui::WorldText>(sign)->enabled = false;
    draw("sign-without-text");
    JAGE_CHECK(renderer.procedural_draws() == 0);
    const auto blank = image;
    std::printf("    draws with lettering %u, without %u\n", with_sign, renderer.stats().draws);
    JAGE_CHECK(with_sign == renderer.stats().draws + 1);
    std::size_t ink = 0;
    if (blank.size() == visible.size()) for (std::size_t i = 0; i < blank.size(); i += 4)
        if (std::abs(static_cast<int>(visible[i]) - blank[i]) > 25) ++ink;
    std::printf("    %zu pixels of ink\n", ink);
    JAGE_CHECK(ink > width / 2 && ink < width * height / 10);
    world.get<ui::WorldText>(sign)->enabled = true;
    world.get<scene::Transform>(sign)->position.z = -3.2f;
    draw({});
    JAGE_CHECK(image == blank);
    world.get<ui::WorldText>(sign)->depth = ui::WorldDepth::AlwaysOnTop;
    draw({});
    JAGE_CHECK(image != blank);
    world.get<ui::WorldText>(sign)->depth = ui::WorldDepth::Tested;
    world.get<scene::Transform>(sign)->position.z = -2.639f;
    draw({});
    const auto twin = world.create<scene::Transform, ui::WorldText>();
    *world.get<ui::WorldText>(twin) = *world.get<ui::WorldText>(sign);
    world.get<scene::Transform>(twin)->position = {-2, 1.54f, -8};
    draw({});
    rn::ProceduralView view{world, settings, {}, {}, {}, width, height};
    view.camera.world.m[12] = -1.48f;
    view.projection.m[5] = 1.73205f;
    std::vector<rn::ProceduralDraw> draws;
    const auto collect = [&] {
        draws.clear();
        source->begin_frame(renderer, world, settings);
        source->collect(renderer, view, draws);
    };
    collect();
    JAGE_CHECK(draws.size() == 2 && draws[0].mesh == draws[1].mesh);
    test_alloc::start();
    for (int i = 0; i < 120; ++i) collect();
    const auto costs = test_alloc::stop();
    std::printf("    120 frames with two signs: %llu allocations\n", static_cast<unsigned long long>(costs.thread_count));
    JAGE_CHECK(costs.thread_count == 0);
    assets.fonts.fonts->set_clock(ui::GlyphClock::Wall);
    ui::hold_glyph_jobs(true);
    ui::set_world_text(world, twin, "Market");
    collect();
    JAGE_CHECK(source->unsettled() && draws.size() == 2 && draws[0].mesh == draws[1].mesh);
    ui::hold_glyph_jobs(false);
    assets.fonts.fonts->set_clock(ui::GlyphClock::Fixed);
    draw({});
    JAGE_CHECK(!source->unsettled());
    collect();
    JAGE_CHECK(draws.size() == 2 && draws[0].mesh != draws[1].mesh);
    const auto serial = renderer.meshes().serial();
    ui::set_world_text(world, twin, "Market");
    collect();
    JAGE_CHECK(renderer.meshes().serial() == serial);
    world.get<ui::WorldText>(twin)->facing = ui::WorldFacing::Billboard;
    world.get<ui::WorldText>(twin)->sorting_layer = 7;
    world.get<ui::WorldText>(twin)->order_in_layer = -3;
    view.camera.world.m[0] = 0; view.camera.world.m[2] = -1;
    view.camera.world.m[8] = 1; view.camera.world.m[10] = 0;
    collect();
    const auto turned = std::ranges::find(draws, twin.id(), &rn::ProceduralDraw::entity);
    JAGE_CHECK(turned != draws.end() && turned->place->world.m[8] == 1 && turned->sorting_layer == 7 && turned->order_in_layer == -3);
    world.get<ui::WorldText>(twin)->max_distance = 1;
    collect();
    JAGE_CHECK(draws.size() == 1 && draws.front().entity == sign.id());
    world.destroy(twin);
    if (!dir.empty()) {
        world.get<scene::Transform>(street.camera)->position = {-2.25f, 1.54f, -1.45f};
        for (const int size : {32, 48, 64}) {
            JAGE_CHECK(assets.load(*device, static_cast<float>(size), error));
            draw("near-" + std::to_string(size));
        }
        JAGE_CHECK(assets.load(*device, 48, error));
        const auto pair = [&](const std::string& name, schema::Vec3 position, float angle) {
            auto& camera = *world.get<scene::Transform>(street.camera);
            camera.position = position;
            camera.rotation = {0, std::sin(angle / 2), 0, std::cos(angle / 2)};
            settings.msaa = 4;
            settings.aa_method = rn::AaMethod::None;
            draw(name + "-msaa");
            settings.msaa = 1;
            settings.aa_method = rn::AaMethod::Temporal;
            for (int i = 0; i < 8; ++i) draw(i == 7 ? name + "-temporal" : "");
        };
        pair("far", {-1.48f, 1.6f, 10}, 0);
        pair("angle", {1.8f, 1.6f, -1.32f}, 1.25f);
    }
    renderer.remove_procedural_source(source.get());
}

JAGE_TEST(world_text, four_name_plates_keep_their_screen_size_on_a_street) {
    ui::link_ui_components();
    auto device = test::try_create_native_device("world-labels", true);
    if (!test::require_graphics_device(device, "world labels")) return;
    jobs::ScopedStart jobs;
    rn::Renderer renderer(*device);
    std::string error, dir;
    (void)platform::get_env("JAGE_WORLD_LABEL_PICTURES", dir);
    const std::uint32_t width = dir.empty() ? 960 : 1920, height = width * 9 / 16;
    JAGE_CHECK(renderer.init(error));
    ecs::World world;
    rn::AaScene street;
    rn::AaSceneOptions options;
    options.mover = options.foliage = options.wires = false;
    JAGE_CHECK(rn::build_aa_scene(renderer, world, rn::AaSceneKind::Flight, options, width, height, street, error));
    Street stage{renderer, world};
    const auto sign = stage.sign();
    world.get<ui::WorldText>(sign)->enabled = false;
    pedestrian(stage, "Mira", -1.88f, -8.18f, 0.53f, {0.72f, 0.085f, 0.036f}, {0.68f, 0.35f, 0.185f}, 2);
    pedestrian(stage, "Rowan", -0.8f, -10.35f, 0.26f, {0.038f, 0.255f, 0.205f}, {0.32f, 0.128f, 0.07f}, 0);
    pedestrian(stage, "Jun", 0.78f, -12.5f, -0.43f, {0.71f, 0.348f, 0.04f}, {0.74f, 0.41f, 0.23f}, 1);
    pedestrian(stage, "Ellis", 1.72f, -8.8f, -0.64f, {0.032f, 0.21f, 0.59f}, {0.45f, 0.192f, 0.082f}, 1);
    auto& eye = *world.get<scene::Transform>(street.camera);
    eye.position = {0, 1.58f, -4.5f};
    eye.rotation = {-0.064f, 0, 0, 0.99795f};
    auto settings = rn::aa_scene_settings(width, height);
    settings.msaa = 4;
    settings.shadows = true;
    ecs::Query suns(world, ecs::QueryDesc{{ecs::type_id<rn::Light>()}, {}, {}, {}, false});
    for (auto& chunk : suns.chunks()) for (auto e : chunk.entities()) world.get<rn::Light>(e)->shadows = true;
    std::vector<std::uint8_t> background, image;
    world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(world, settings, background, error));
    Assets assets;
    JAGE_CHECK(assets.load(*device, 48, error));
    ui::Painter painter(assets.fonts.fonts);
    ui::Document doc;
    const float scale = dir.empty() ? 1 : 1.5f;
    doc.set_size(static_cast<float>(width) / scale, static_cast<float>(height) / scale);
    doc.set_pixel_grid(scale);
    doc.set_measure(painter.measure());
    doc.root().on_paint = [&](ui::Element&, ui::DrawList& list, const ui::Rect& rect) {
        list.image(rect, {407, width, height}, {1, 1, 1, 1});
    };
    ui::LabelLayer labels(world, doc);
    const auto camera = renderer.upcoming_camera(world, settings);
    labels.update_labels(camera, settings, 0);
    JAGE_CHECK(labels.stats().shown == 4);
    const auto upload = [&](ui::CanvasRenderer& canvas) { canvas.register_image(407, width, height, background); };
    const bool ok = ui::render_document_to_image(*device, doc, painter, width, height, image, error, {}, upload, scale);
    JAGE_CHECK(ok && image.size() == background.size());
    std::size_t changed = 0;
    if (ok && image.size() == background.size()) for (std::size_t i = 0; i < image.size(); i += 4)
        if (std::abs(static_cast<int>(image[i]) - background[i]) > 25) ++changed;
    JAGE_CHECK(changed > 1000 && changed < width * height / 10);
    if (!dir.empty() && ok) JAGE_CHECK(rn::write_aa_frame(dir, "name-plates", width, height, image, error));
}
}  // namespace

#if defined(JAGE_TESTGAME_ASSEMBLY)
JAGE_TEST(world_text, the_managed_ticket_office_displays_the_sale) {
    namespace p = jage::platform;
    auto device = jage::test::try_create_native_device("ticket-office", true);
    if (!jage::test::require_graphics_device(device, "the ticket office")) return;
    const auto backend = device->capabilities().backend;
    const auto adapter = jage::test::reference_adapter(device->capabilities());
    device.reset();
    const jage::test::TempDir dir("ticket-office");
    const auto project = p::join(dir.path(), "project");
    std::string error;
    if (!jage::test::copy_project(JAGE_TESTGAME_PROJECT, project, error)) {
        std::printf("    %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    const auto shot = p::join(dir.path(), "office.png");
    const std::string_view args[] = {"play", project, "--scene", "TicketOffice", "--assembly", JAGE_TESTGAME_ASSEMBLY, "--offscreen",
                                     "--no-splash", "--fixed-hz", "60", "--frames", "24", "--size", "640x360", "--low-dpi", "--screenshot", shot};
    const std::pair<std::string, std::string> env[] = {{"JAGE_TESTGAME_HOOK", "ticket-office"}};
    p::ProcessResult run;
    const bool sold = p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, run, dir.path(), env) &&
                      run.exit_code == 0 && run.stdout_text.contains("ticket office issued one ticket");
    if (!sold) std::printf("    play (%d) %s %s\n", run.exit_code, run.stdout_text.c_str(), run.stderr_text.c_str());
    JAGE_CHECK(sold);
    std::vector<std::uint8_t> bytes, reference;
    jage::assets::Image image;
    const bool read = p::read_file(shot, bytes) && jage::assets::decode_png(bytes, image, error);
    JAGE_CHECK(read && image.width == 640 && image.height == 360);
    if (!read || !sold) return;
    const std::string file = std::string(JAGE_RENDERER_REFS) + "/ticket-office" + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    if (jage::test::load_reference(file, image.pixels, reference, jage::renderer::owns_reference(backend)))
        JAGE_CHECK(jage::test::compare_with_reference(image.pixels, reference, 2, adapter).holds);
}
#endif
