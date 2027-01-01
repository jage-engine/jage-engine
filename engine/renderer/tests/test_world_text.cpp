#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/process.hpp"
#include "jage/renderer/aa_scene.hpp"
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

struct Street {
    rn::Renderer& renderer;
    ecs::World& world;
    std::uint64_t next = 9000000;
    std::uint64_t paint(float r, float g, float b) {
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r; m.base_color[1] = g; m.base_color[2] = b;
        m.smoothness = 0.25f;
        const auto id = next++;
        renderer.bind_material(id, renderer.materials().add("sign/" + std::to_string(id), m, "Lit", false, false));
        return id;
    }
    void block(std::uint64_t material, schema::Vec3 p, schema::Vec3 size, float angle = 0, bool round = false) {
        const auto e = world.create<scene::Transform, rn::MeshRenderer>();
        auto& transform = *world.get<scene::Transform>(e);
        transform.position = p;
        transform.scale = size;
        transform.rotation = {0, 0, std::sin(angle / 2), std::cos(angle / 2)};
        auto& mesh = *world.get<rn::MeshRenderer>(e);
        mesh.mesh.id = round ? 8999998 : 8999999;
        mesh.material.id = material;
    }
    ecs::Entity sign() {
        renderer.bind_mesh(8999999, renderer.meshes().find("aa/cube"));
        renderer.bind_mesh(8999998, renderer.meshes().find("aa/sphere"));
        const auto lawn = paint(0.15f, 0.26f, 0.07f), river = paint(0.055f, 0.29f, 0.42f), wood = paint(0.19f, 0.095f, 0.04f);
        const std::uint64_t leaves[] = {paint(0.12f, 0.28f, 0.043f), paint(0.22f, 0.38f, 0.075f), paint(0.054f, 0.18f, 0.064f)};
        block(lawn, {3.8f, 0, -20}, {3.4f, 0.12f, 60});
        block(river, {12.5f, 0, -20}, {14, 0.05f, 60});
        block(lawn, {37, 0, -20}, {35, 0.15f, 60});
        for (int i = 0; i < 16; ++i) {
            const float z = -5.0f - static_cast<float>(i % 8) * 5.7f, x = i < 8 ? 4.65f : 20.25f;
            block(wood, {x, 1.65f, z}, {0.24f, 3.3f, 0.24f});
            for (int j = 0; j < 11; ++j) {
                const float f = static_cast<float>(i * 3 + j * 7);
                const float y = 3.55f + 0.68f * std::cos(f * 3);
                block(leaves[(i + j) % 3], {x + 0.94f * std::cos(f), y, z + 1.15f * std::sin(f)}, {2.65f, 2.71f, 2.87f}, 0, true);
            }
            if (i < 8) {
                block(wood, {2.22f, 0.51f, z}, {0.13f, 1.02f, 0.13f});
                block(wood, {2.22f, 0.51f, z - 2.85f}, {0.13f, 1.02f, 0.13f});
            }
        }
        for (float y : {0.42f, 0.92f}) block(wood, {2.22f, y, -26.375f}, {0.09f, 0.105f, 42.75f});
        for (int j = 0; j < 14; ++j)
            block(leaves[j % 3], {-1.0f + 4.0f * static_cast<float>(j), -0.5f, -48.0f}, {21, 13 + 6 * std::sin(static_cast<float>(j)), 12}, 0, true);
        const auto stone = paint(0.52f, 0.39f, 0.27f), mortar = paint(0.27f, 0.20f, 0.15f), sand = paint(0.63f, 0.51f, 0.38f);
        const auto brass = paint(0.95f, 0.63f, 0.19f), enamel = paint(0.014f, 0.075f, 0.077f), edge = paint(0.015f, 0.022f, 0.027f);
        block(mortar, {-3.4f, 1.08f, -2.91f}, {4.78f, 2.16f, 0.26f});
        for (int j = 0; j < 12; ++j) for (int i = 0; i < 9; ++i) {
            const float wide = i == 0 && (j % 2) != 0 ? 0.30f : 0.60f;
            const float at = -1.0f - 0.60f * static_cast<float>(i) + ((j % 2) != 0 && i != 0 ? 0.30f : 0.0f);
            block((i + j * 3) % 7 == 0 ? sand : stone, {at - wide / 2, 0.09f + 0.18f * static_cast<float>(j), -2.90f}, {wide - 0.01f, 0.172f, 0.28f});
        }
        block(sand, {-3.5f, 2.21f, -2.90f}, {5.10f, 0.1f, 0.39f});
        block(edge, {-2.25f, 1.54f, -2.715f}, {2.15f, 0.65f, 0.10f});
        block(brass, {-2.25f, 1.54f, -2.66f}, {2.09f, 0.59f, 0.014f});
        block(enamel, {-2.25f, 1.54f, -2.65f}, {2.06f, 0.56f, 0.012f});
        for (float dx : {-0.97f, 0.97f}) for (float dy : {-0.22f, 0.22f})
            block(brass, {-2.25f + dx, 1.54f + dy, -2.64f}, {0.016f, 0.016f, 0.012f}, 0.785f);
        block(brass, {-1.53f, 1.54f, -2.64f}, {0.27f, 0.034f, 0.012f});
        for (float side : {-1.0f, 1.0f})
            block(brass, {-1.435f, 1.54f + 0.05f * side, -2.64f}, {0.15f, 0.034f, 0.012f}, -side * 0.785f);
        const auto e = world.create<scene::Transform, ui::WorldText>();
        world.get<scene::Transform>(e)->position = {-2.46f, 1.54f, -2.639f};
        auto& text = *world.get<ui::WorldText>(e);
        text.text = schema::intern("River Walk");
        text.size = 0.26f;
        text.color = {1, 0.96f, 0.83f, 1};
        text.lighting = ui::WorldLighting::Lit;
        return e;
    }
};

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

void pedestrian(Street& street, const char* name, float x, float z, float yaw, schema::Vec3 coat, schema::Vec3 skin, int hat) {
    const auto cloth = street.paint(coat.x, coat.y, coat.z), face = street.paint(skin.x, skin.y, skin.z);
    const auto dark = street.paint(0.014f, 0.021f, 0.029f), trousers = street.paint(0.045f, 0.083f, 0.132f);
    const auto trim = street.paint(0.80f, 0.56f, 0.23f), hair = street.paint(0.063f, 0.030f, 0.019f);
    const auto white = street.paint(0.84f, 0.81f, 0.69f);
    const auto part = [&](std::uint64_t material, float dx, float y, float dz, float w, float h, float d) {
        const auto e = street.world.create<scene::Transform, rn::MeshRenderer>();
        auto& t = *street.world.get<scene::Transform>(e);
        t.position = {x + dx * std::cos(yaw) + dz * std::sin(yaw), y, z + dz * std::cos(yaw) - dx * std::sin(yaw)};
        t.rotation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
        t.scale = {w, h, d};
        auto& mesh = *street.world.get<rn::MeshRenderer>(e);
        mesh.mesh.id = 8999999;
        mesh.material.id = material;
    };
    for (float side : {-1.0f, 1.0f}) {
        const float foot = side * 0.045f;
        part(dark, side * 0.106f, 0.068f, foot + 0.04f, 0.178f, 0.136f, 0.28f);
        part(white, side * 0.106f, 0.014f, foot + 0.04f, 0.180f, 0.028f, 0.282f);
        part(trousers, side * 0.106f, 0.487f, foot, 0.17f, 0.74f, 0.184f);
        part(cloth, side * 0.279f, 1.116f, -foot, 0.144f, 0.527f, 0.19f);
        part(trim, side * 0.279f, 0.893f, -foot, 0.146f, 0.043f, 0.192f);
        part(face, side * 0.279f, 0.796f, -foot, 0.122f, 0.148f, 0.139f);
    }
    part(cloth, 0, 1.092f, 0, 0.418f, 0.61f, 0.296f);
    part(dark, 0, 1.068f, 0.15f, 0.016f, 0.56f, 0.01f);
    part(trim, 0, 1.375f, 0, 0.427f, 0.09f, 0.318f);
    part(trim, -0.106f, 1.22f, 0.15f, 0.078f, 0.036f, 0.014f);
    part(face, 0, 1.602f, 0, 0.358f, 0.374f, 0.313f);
    part(hair, 0, 1.768f, -0.005f, 0.389f, 0.12f, 0.352f);
    part(hair, 0, 1.63f, -0.142f, 0.38f, 0.246f, 0.075f);
    part(hair, -0.148f, 1.682f, 0.143f, 0.075f, 0.117f, 0.046f);
    part(hair, 0.156f, 1.689f, 0.138f, 0.055f, 0.104f, 0.052f);
    for (float side : {-1.0f, 1.0f}) {
        part(dark, side * 0.086f, 1.599f, 0.16f, 0.031f, 0.053f, 0.012f);
        part(white, side * 0.086f, 1.611f, 0.167f, 0.01f, 0.012f, 0.004f);
    }
    part(hair, 0, 1.499f, 0.158f, 0.068f, 0.012f, 0.008f);
    if (hat == 1) {
        part(cloth, 0, 1.831f, 0, 0.399f, 0.115f, 0.353f);
        part(dark, 0, 1.771f, 0.099f, 0.407f, 0.036f, 0.415f);
    } else if (hat == 2) {
        part(trim, 0, 1.80f, 0, 0.412f, 0.101f, 0.363f);
        part(cloth, 0, 1.862f, 0, 0.361f, 0.119f, 0.33f);
    }
    const auto e = street.world.create<scene::Transform, ui::WorldLabel>();
    street.world.get<scene::Transform>(e)->position = {x, 0, z};
    auto& label = *street.world.get<ui::WorldLabel>(e);
    label.offset = {0, 1.95f, 0};
    label.gap = 9;
    label.text = schema::intern(name);
    label.moves = 3;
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
