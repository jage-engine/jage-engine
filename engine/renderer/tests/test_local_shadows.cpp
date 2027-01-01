// Spot and point lights' cached shadows (manual 15, "Local light shadows").
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <map>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/platform/file.hpp"
#include "jage/core/json.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/local_shadows.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;
namespace ls = jage::renderer::local_shadows;

namespace {
struct Device {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Device() {
        device = jage::test::try_create_native_device("local-shadow-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); }
    }
};
Device& device() { static Device d; return d; }

// A hall of boxes under a grid of shadowed lamps, the camera above one end.
struct Hall {
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> boxes, lamps;
    jage::ecs::Entity camera;
    std::uint64_t next_id = 581001;
    std::uint32_t cube = 0, material = 0;
    explicit Hall(rn::Renderer& renderer, std::uint32_t columns, std::uint32_t rows, std::uint32_t spots, float spacing = 6) {
        cube = renderer.meshes().add_primitive("test/local-shadow-cube", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        material = renderer.materials().add("test/local-shadow-grey", m, "Lit", false, false);
        const float w = static_cast<float>(columns) * spacing, d = static_cast<float>(rows) * spacing;
        (void)box(renderer, {0, -0.1f, -d / 2}, {w + 4, 0.2f, d + 4});
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        for (std::uint32_t r = 0; r < rows; ++r)
            for (std::uint32_t c = 0; c < columns; ++c) {
                const float x = (static_cast<float>(c) + 0.5f) * spacing - w / 2, z = -(static_cast<float>(r) + 0.5f) * spacing;
                boxes.push_back(box(renderer, {x + 0.9f, 0.4f, z + 0.6f}, {0.8f, 0.8f, 0.8f}));
                const jage::ecs::Entity e = world.create(light_types);
                world.get<jage::scene::Transform>(e)->position = {x, 2.2f, z};
                rn::Light* l = world.get<rn::Light>(e);
                l->kind = rn::LightKind::Point; l->unit = rn::LightUnit::Lumen; l->intensity = 800; l->range = spacing * 0.75f; l->shadows = true;
                lamps.push_back(e);
            }
        for (std::uint32_t i = 0; i < spots; ++i) {
            const jage::ecs::Entity e = world.create(light_types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = {static_cast<float>(i) * 3 - w / 2 + 2, 4.5f, -d - 1};
            t->rotation = {-0.70710678f, 0, 0, 0.70710678f};
            rn::Light* l = world.get<rn::Light>(e);
            l->kind = rn::LightKind::Spot; l->unit = rn::LightUnit::Lumen; l->intensity = 2000; l->range = 8; l->spot_angle = 60; l->shadows = true;
            lamps.push_back(e);
        }
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(cam_types);
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(camera);
        eye->position = {0, 6, 4};
        eye->rotation = rn::quat_from_euler_degrees(-30, 0, 0);
        world.advance_tick();
    }
    jage::ecs::Entity box(rn::Renderer& renderer, const jage::schema::Vec3& position, const jage::schema::Vec3& scale) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = position; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, material);
        return e;
    }
};

rn::RenderSettings hall_settings() {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180;
    return s;
}
std::uint32_t local_views(const rn::Renderer& r) { std::uint32_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind != 0 ? 1u : 0u; return n; }
}  // namespace

namespace {
struct LampPlans {
    ls::Cache cache;
    ls::Settings settings;
    std::vector<ls::Grant> grants;
    ls::Request a, b;
    LampPlans() {
        a.key = 1; a.faces = 6; a.range = 4; a.diameter = 128;
        b = a; b.key = 2; b.position.x = 12;
    }
    bool ask(const ls::Request& lamp, std::uint32_t mask = 1, bool main = true) {
        settings.track = main;
        settings.layers = mask;
        if (main) ++cache.frame;
        cache.plan({&lamp, 1}, settings, grants);
        JAGE_CHECK(grants.size() == 1 && grants[0].size == 128);
        return grants[0].render;
    }
};
}  // namespace

JAGE_TEST(shadows, alternating_lamp_lists_keep_both_sets_of_depths) {
    LampPlans p;
    for (int i = 0; i < 4; ++i) { p.ask(p.a); p.ask(p.b); }
    const auto warm = p.cache.drawn_total();
    for (std::uint32_t i = 0; i < ls::kUnseenFrames; ++i) { p.ask(p.a); p.ask(p.b); }
    std::printf("    alternating lists: %llu extra views, side %u\n", static_cast<unsigned long long>(p.cache.drawn_total() - warm), p.cache.side());
    JAGE_CHECK(p.cache.drawn_total() == warm);
    const ls::Box at_a{{-1, -1, -1}, {1, 1, 1}};
    p.cache.invalidate({&at_a, 1});
    JAGE_CHECK(!p.ask(p.b) && p.ask(p.a) && !p.ask(p.a));
    p.cache.switch_layers({&at_a, 1});
    JAGE_CHECK(!p.ask(p.b) && p.ask(p.a) && !p.ask(p.a));
}

JAGE_TEST(shadows, alternating_caster_masks_keep_distinct_faces_within_the_atlas_cap) {
    LampPlans p;
    for (int i = 0; i < 3; ++i) { p.ask(p.a, 3, false); p.ask(p.a); }
    const bool left = p.ask(p.a, 3, false);
    const ls::Grant first = p.grants.front();
    const bool right = p.ask(p.a);
    const bool apart = first.x[0] != p.grants.front().x[0] || first.y[0] != p.grants.front().y[0];
    std::printf("    alternating masks: left %d right %d apart %d\n", left, right, apart);
    JAGE_CHECK(!left && !right && apart);
    const ls::Box here{{0, 0, 0}, {1, 1, 1}};
    p.cache.switch_layers({&here, 1});
    JAGE_CHECK(p.ask(p.a, 3, false) && p.ask(p.a) && !p.ask(p.a, 3, false));
}

JAGE_TEST(shadows, alternating_lists_grow_the_atlas_before_evicting_a_camera) {
    LampPlans p;
    p.a.faces = p.b.faces = 1;
    p.settings.atlas_cap = 512;
    ls::Request lamps[] = {p.a, p.b, p.a, p.b};
    lamps[2].key = 3; lamps[3].key = 4;
    for (int i = 0; i < 3; ++i) {
        ++p.cache.frame;
        p.cache.plan(lamps, p.settings, p.grants);
        if (i > 1) JAGE_CHECK(!p.grants[0].render);
        auto extra = p.a;
        extra.key = 5;
        if (i == 0) p.ask(extra);
        else JAGE_CHECK(!p.ask(extra));
    }
    JAGE_CHECK(p.cache.side() == 512 && p.cache.counts().repacks == 0);
}

JAGE_TEST(shadows, a_lamp_drawn_by_the_first_screen_camera_already_has_depths) {
    LampPlans p;
    const bool left = p.ask(p.a, 1, false);
    const bool right = p.ask(p.a);
    std::printf("    equal picks: left %d right %d\n", left, right);
    JAGE_CHECK(left && !right);
}

JAGE_TEST(shadows, a_camera_skips_a_moving_draw_only_with_its_own_depths) {
    for (const unsigned cap : {1024u, 512u}) {
        LampPlans p;
        p.a.moving = true;
        p.b.faces = 1;
        p.settings.moving_interval = 2;
        p.settings.atlas_cap = cap;
        const ls::Request both[] = {p.a, p.b};
        unsigned draws = 0, borrowed = 0;
        std::uint64_t warm = 0;
        for (int i = 0; i < 8; ++i) {
            if (i == 4) warm = p.cache.drawn_total();
            p.settings.track = false;
            p.cache.plan(both, p.settings, p.grants);
            const auto left = p.grants.front();
            p.settings.track = true;
            ++p.cache.frame;
            p.cache.plan({both, 1}, p.settings, p.grants);
            const auto& right = p.grants.front();
            JAGE_CHECK(left.layered && right.layered && left.size == 128 && right.size == 128);
            if (i < 4) continue;
            draws += (left.moving_render ? 1u : 0u) + (right.moving_render ? 1u : 0u);
            if (left.mx[0] == right.mx[0] && left.my[0] == right.my[0] && (!left.moving_render || !right.moving_render)) ++borrowed;
        }
        const auto extra = p.cache.drawn_total() - warm;
        std::printf("    interval 2, cap %u: %u moving draws, %u borrowed, %llu extra static views\n",
                    cap, draws, borrowed, static_cast<unsigned long long>(extra));
        JAGE_CHECK(borrowed == 0 && draws == (cap == 1024 ? 4u : 8u) && extra == 0);
    }
}

// The first camera looks at the lamp while its casters change every frame, the frame camera lists eight more lamps.
JAGE_TEST(shadows, a_lamp_whose_casters_change_costs_two_cameras_one_tile_and_no_other_lamp_a_redraw) {
    LampPlans p;
    p.settings.atlas_cap = 512;
    std::vector<ls::Request> lamps(9, p.a);
    for (std::size_t i = 0; i < lamps.size(); ++i) {
        lamps[i].key = i + 1;
        lamps[i].faces = 1;
        lamps[i].position.x = 12.0f * static_cast<float>(i);
    }
    std::uint64_t casters = 0, torch = 0, others = 0;
    const ls::Cache::Picks picks = [&](std::span<const std::uint32_t>, std::vector<ls::PickDigest>& out) { out.front().all = casters; };
    for (int i = 0; i < 44; ++i) {
        ++casters;
        for (const bool main : {false, true}) {
            p.settings.track = main;
            if (main) ++p.cache.frame;
            p.cache.plan({lamps.data(), main ? lamps.size() : std::size_t{1}}, p.settings, p.grants, picks);
            if (i < 4) continue;
            for (std::size_t k = 0; k < p.grants.size(); ++k)
                if (p.grants[k].render) ++(k == 0 ? torch : others);
        }
    }
    std::printf("    40 frames of a carried lamp: %llu draws of it, %llu of the eight others, side %u\n",
                static_cast<unsigned long long>(torch), static_cast<unsigned long long>(others), p.cache.side());
    JAGE_CHECK(torch == 40 && others == 0 && p.cache.side() == 512);
}

// Every camera lists every lamp. One player walks up to it, the frame camera, the other player's, stays far off.
JAGE_TEST(shadows, a_lamp_gets_the_face_of_the_screen_camera_that_sees_it_largest) {
    LampPlans p;
    const auto look = [&](std::uint64_t camera, float diameter, bool screen = true) {
        p.a.diameter = diameter;
        p.settings.track = camera == 0;
        p.settings.screen = screen;
        p.settings.camera = camera;
        if (camera == 0) ++p.cache.frame;
        p.cache.plan({&p.a, 1}, p.settings, p.grants);
        return p.grants.front().size;
    };
    std::uint32_t near = 0, far = 0;
    for (const float diameter : {40.0f, 90.0f, 200.0f, 420.0f, 800.0f}) { near = look(7, diameter); far = look(0, 40); }
    const auto drawn = p.cache.drawn_total();
    for (int i = 0; i < 3; ++i) { near = look(7, 800); far = look(0, 40); }
    const auto extra = p.cache.drawn_total() - drawn;
    std::printf("    a lamp one player walks up to: face %u, %u for the other far off, %llu views drawn at rest\n", near, far, static_cast<unsigned long long>(extra));
    JAGE_CHECK(near == 1024 && far == 1024 && extra == 0);
    // he is gone: his size stands for a while, then the one who is left sets it
    std::uint32_t kept = 0;
    for (std::uint32_t i = 1; i < ls::kUnseenFrames; ++i) kept = look(0, 40);
    const auto alone = look(0, 40);
    // a target texture's camera beside the lamp changes nothing for the screen, and sets the size where no screen camera is left
    const auto beside = look(9, std::numeric_limits<float>::infinity(), false);
    const auto after = look(0, 40);
    p.cache.frame += ls::kUnseenFrames + 1;
    const auto own = look(9, 300, false);
    std::printf("    he leaves: %u for %u frames, then %u; a target texture's camera beside it %u, then %u, alone %u\n", kept, ls::kUnseenFrames, alone, beside, after, own);
    JAGE_CHECK(kept == 1024 && alone == 64 && beside == 64 && after == 64 && own == 256);
}

JAGE_TEST(shadows, a_camera_drawn_every_second_frame_draws_its_moving_depths_each_time) {
    LampPlans p;
    p.a.moving = true;
    p.settings.moving_interval = 2;
    unsigned asked = 0, moving = 0, at_rest = 0;
    for (int i = 0; i < 12; ++i) {
        if (i % 2 == 1) {
            p.settings.track = false;
            p.cache.plan({&p.a, 1}, p.settings, p.grants);
            if (i > 4) {
                ++asked;
                moving += p.grants.front().moving_render ? 1u : 0u;
                at_rest += p.grants.front().render ? 1u : 0u;
            }
        }
        p.settings.track = true;
        ++p.cache.frame;
        p.cache.plan({&p.a, 1}, p.settings, p.grants);
    }
    std::printf("    %u draws of the moving layer in %u pictures, %u of the casters at rest\n", moving, asked, at_rest);
    JAGE_CHECK(asked == 4 && moving == asked && at_rest == 0);
}

namespace {
struct Rooms : Hall {
    using Transform = jage::scene::Transform;
    static constexpr std::uint32_t left_layer = 1u << 28, right_layer = 1u << 29;
    jage::ecs::Entity left, post;
    explicit Rooms(rn::Renderer& renderer, bool masks, bool pair = false) : Hall(renderer, 2, 1, 0, 8) {
        left = world.create<Transform, rn::Camera>();
        for (const auto eye : {left, camera}) {
            const bool right = eye == camera;
            auto& t = *world.get<Transform>(eye);
            t.position = {right ? 4.0f : -4.0f, 8, -4};
            t.rotation = rn::quat_from_euler_degrees(-90, 0, 0);
            auto& c = *world.get<rn::Camera>(eye);
            c.viewport = {right ? 0.5f : 0.0f, 0, 0.5f, 1};
            c.orthographic = true;
            c.ortho_size = 4;
            c.priority = right ? 1 : 0;
            c.layers = masks ? ~(right ? right_layer : left_layer) : ~0u;
        }
        for (const auto lamp : lamps) {
            auto& light = *world.get<rn::Light>(lamp);
            light.range = 4.5f;
            rn::set_reference_intensity(light, 2.0f);
        }
        for (const float x : {-8.0f, 0.0f, 8.0f}) (void)box(renderer, {x, 1.5f, -4}, {0.2f, 3, 8});
        for (const float z : {-8.0f, 0.0f}) (void)box(renderer, {0, 1.5f, z}, {16, 3, 0.2f});
        post = box(renderer, {-4.8f, 0.6f, -4.6f}, {0.6f, 1.2f, 0.6f});
        auto& mr = *world.get<rn::MeshRenderer>(post);
        mr.layers = pair ? left_layer : right_layer;
        mr.shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
        if (pair) {
            const auto body = box(renderer, {3.2f, 0.6f, -4.6f}, {0.6f, 1.2f, 0.6f});
            world.get<rn::MeshRenderer>(body)->layers = right_layer;
        }
        world.advance_tick();
    }
};

enum class Change { None, Move, Appear, Leave, Material };
void check_rooms(bool masks, Change change, bool away = false, bool pair = false, unsigned face = 128) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    Rooms rooms(renderer, masks, pair);
    auto& world = rooms.world;
    if (change == Change::Appear) world.set_enabled(rooms.post, false);
    auto s = hall_settings();
    s.width = 384; s.height = 192;
    s.local_shadow_resolution = face;
    s.local_shadow_atlas = 1024;
    s.local_shadow_moving_interval = 1;
    std::string error;
    std::vector<std::uint8_t> image;
    const auto frame = [&] {
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, image, error));
        JAGE_CHECK(renderer.stats().cameras == 2);
    };
    for (int i = 0; i < 5; ++i) frame();
    const auto original = image;
    const auto start = renderer.local_shadow_views_drawn();
    unsigned moving = 0, passes = 0;
    for (int i = 0; i < 3; ++i) {
        frame();
        moving += renderer.stats().local_shadow_views_moving;
        for (const auto& g : renderer.camera_graphs())
            for (const auto& p : g->frame_data().passes) if (!p.culled && p.name == "local-shadows") ++passes;
    }
    const auto views = renderer.local_shadow_views_drawn() - start;
    const auto lamps = renderer.local_shadow_state();
    JAGE_CHECK(lamps.lights.size() == 2 && lamps.atlas <= s.local_shadow_atlas);
    for (const auto& lamp : lamps.lights) JAGE_CHECK(lamp.face == face && lamp.faces == 6);
    if (away) {
        world.get<Rooms::Transform>(rooms.left)->rotation = {};
        world.get<rn::Camera>(rooms.left)->layers = ~Rooms::right_layer;
        frame();
    }
    switch (change) {
    case Change::Move: world.get<Rooms::Transform>(rooms.post)->position.z += 1.2f; break;
    case Change::Appear: world.set_enabled(rooms.post, true); break;
    case Change::Leave: world.destroy(rooms.post); break;
    case Change::Material: {
        rn::GpuMaterial m;
        m.flags = rn::kAlphaClip;
        m.base_color[3] = 0;
        m.sampler = renderer.textures().sampler();
        renderer.bind_material(world.get_read<rn::MeshRenderer>(rooms.post)->material.id, renderer.materials().add("test/rooms-cutout", m, "Lit", false, false));
        break;
    }
    case Change::None: break;
    }
    if (away) {
        frame();
        world.get<Rooms::Transform>(rooms.left)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        world.get<rn::Camera>(rooms.left)->layers = ~Rooms::left_layer;
    }
    frame();
    const auto cached = image;
    s.local_shadow_cache = false;
    frame();
    std::printf("    rooms masks=%d pair=%d away=%d change=%d settled static=%llu moving=%u left passes=%u changed=%d identical=%d\n",
                masks, pair, away, static_cast<int>(change), static_cast<unsigned long long>(views), moving, passes, original != cached, image == cached);
    JAGE_CHECK(views == 0 && moving == 0 && passes == 0);
    JAGE_CHECK(!image.empty() && image == cached && (original != cached) == (change != Change::None));
}
}  // namespace

// The right camera is the frame's. Everything it lists is drawn anew, and the left room's faces stay as they were.
JAGE_TEST(shadows, a_full_redraw_of_one_room_keeps_the_lamp_faces_of_the_other) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    Rooms rooms(renderer, false);
    const auto body = rooms.box(renderer, {3.2f, 0.6f, -4.6f}, {0.6f, 1.2f, 0.6f});
    auto s = hall_settings();
    s.width = 384; s.height = 192;
    s.local_shadow_resolution = 128;
    s.local_shadow_atlas = 1024;
    s.local_shadow_moving_interval = 1;
    std::string error;
    std::vector<std::uint8_t> image;
    const auto frame = [&] { rooms.world.advance_tick(); JAGE_CHECK(renderer.render_to_image(rooms.world, s, image, error)); };
    for (int i = 0; i < 5; ++i) frame();
    rooms.world.get<Rooms::Transform>(body)->position.z += 1.2f;
    frame();
    frame();  // the left camera draws before the frame's: it reads its faces after that redraw here
    const auto cached = image;
    s.local_shadow_cache = false;
    frame();
    JAGE_CHECK(!image.empty() && image == cached);
}
JAGE_TEST(shadows, two_rooms_keep_their_lamp_faces_with_equal_and_different_masks) {
    check_rooms(false, Change::None);
    check_rooms(true, Change::None);
    check_rooms(true, Change::None, false, true);
}
JAGE_TEST(shadows, two_rooms_share_the_matching_cube_faces_at_the_low_atlas_limit) {
    check_rooms(true, Change::None, false, true, 256);
    check_rooms(true, Change::Move, false, false, 256);
    check_rooms(true, Change::Material, true, false, 256);
}
JAGE_TEST(shadows, the_first_room_sees_a_moved_shadow_immediately_and_on_return) {
    for (bool away : {false, true}) check_rooms(true, Change::Move, away);
}
JAGE_TEST(shadows, the_first_room_sees_a_new_shadow_immediately_and_on_return) {
    for (bool away : {false, true}) check_rooms(true, Change::Appear, away);
}
JAGE_TEST(shadows, the_first_room_loses_a_removed_shadow_immediately_and_on_return) {
    for (bool away : {false, true}) check_rooms(true, Change::Leave, away);
}
JAGE_TEST(shadows, the_first_room_sees_a_cutout_immediately_and_on_return) {
    for (bool away : {false, true}) check_rooms(true, Change::Material, away);
}

// Both halves of the screen see one spot light turn; a box set down before still counts as moving. The second camera to draw found the static tile
// drawn and kept its own moving depths of the light's last direction.
JAGE_TEST(shadows, a_turning_lamp_on_a_split_screen_at_interval_two_shows_every_frame_as_an_uncached_one) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    using Transform = jage::scene::Transform;
    Hall hall(renderer, 1, 1, 0);
    auto& world = hall.world;
    const auto second = world.create<Transform, rn::Camera>();
    for (const auto eye : {second, hall.camera}) {
        const bool right = eye == hall.camera;
        auto& t = *world.get<Transform>(eye);
        t.position = {right ? 1.0f : -1.0f, 5, 2};
        t.rotation = rn::quat_from_euler_degrees(-45, 0, 0);
        auto& c = *world.get<rn::Camera>(eye);
        c.viewport = {right ? 0.5f : 0.0f, 0, 0.5f, 1};
        c.priority = right ? 1 : 0;
    }
    const auto lamp = hall.lamps.front();
    world.get<Transform>(lamp)->position = {0, 4, -3};
    auto& light = *world.get<rn::Light>(lamp);
    light.kind = rn::LightKind::Spot;
    light.range = 8;
    light.spot_angle = 80;
    light.intensity = 4000;
    const auto turn = [&](int step) { world.get<Transform>(lamp)->rotation = rn::quat_from_euler_degrees(-90.0f + 5.0f * static_cast<float>(step), 0, 0); };
    turn(0);
    const auto crate = hall.box(renderer, {-0.8f, 0.4f, -3.4f}, {0.5f, 0.8f, 0.5f});
    auto s = hall_settings();
    s.width = 384; s.height = 192;
    s.local_shadow_moving_interval = 2;
    std::string error;
    std::vector<std::uint8_t> image;
    const auto frame = [&] {
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, image, error));
        JAGE_CHECK(renderer.stats().cameras == 2);
    };
    for (int i = 0; i < 6; ++i) frame();
    world.get<Transform>(crate)->position.x += 0.3f;
    for (int i = 0; i < 2; ++i) frame();
    constexpr int kSteps = 6;
    std::vector<std::vector<std::uint8_t>> cached;
    int layered = 0, equal = 0;
    for (int i = 1; i <= kSteps; ++i) {
        turn(i);
        frame();
        cached.push_back(image);
        const auto state = renderer.local_shadow_state();
        layered += state.lights.size() == 1 && state.lights.front().moving_faces == 1 ? 1 : 0;
    }
    s.local_shadow_cache = false;
    for (int i = 1; i <= kSteps; ++i) {
        turn(i);
        frame();
        equal += !image.empty() && image == cached[static_cast<std::size_t>(i - 1)] ? 1 : 0;
    }
    std::printf("    %d of %d frames of the turning lamp equal the uncached ones, %d with a moving layer\n", equal, kSteps, layered);
    JAGE_CHECK(layered == kSteps && equal == kSteps && cached.front() != cached.back());
}

// The upper player stands far off and looks away, the other walks up to the lamp: his shadows are those of two players who both stand near it.
JAGE_TEST(shadows, a_second_player_who_walks_up_to_a_lamp_gets_its_fine_shadows) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    using Transform = jage::scene::Transform;
    Hall hall(renderer, 1, 1, 0);
    auto& world = hall.world;
    const auto second = world.create<Transform, rn::Camera>();
    world.get<Transform>(hall.camera)->rotation = rn::quat_from_euler_degrees(0, 180, 0);
    world.get<rn::Camera>(hall.camera)->viewport = {0, 0.5f, 1, 0.5f};
    world.get<rn::Camera>(hall.camera)->priority = 1;
    world.get<rn::Camera>(second)->viewport = {0, 0, 1, 0.5f};
    world.get<Transform>(second)->rotation = rn::quat_from_euler_degrees(-15, 0, 0);
    (void)hall.box(renderer, {-0.6f, 0.4f, -4.5f}, {0.3f, 0.8f, 0.3f});
    auto s = hall_settings();
    s.width = 192; s.height = 384;
    s.local_shadow_resolution = 512;
    std::string error;
    std::vector<std::uint8_t> walked, both;
    const auto frames = [&](int n, float upper, float distance, std::vector<std::uint8_t>& image) {
        world.get<Transform>(hall.camera)->position = {0, 6, upper};
        world.get<Transform>(second)->position = {0, 2.2f, -3 + distance};
        std::uint32_t face = 0;
        for (int i = 0; i < n; ++i) {
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, s, image, error));
            const auto state = renderer.local_shadow_state();
            JAGE_CHECK(renderer.stats().cameras == 2 && state.lights.size() == 1);
            face = state.lights.empty() ? 0u : state.lights.front().face;
        }
        return face;
    };
    const auto far = frames(3, 60, 40, walked);
    for (const float distance : {30.0f, 20.0f, 12.0f, 6.0f}) frames(1, 60, distance, walked);
    const auto near = frames(3, 60, 3, walked), beside = frames(3, 1.6f, 3, both);
    std::size_t apart = 0;
    for (std::size_t i = 0; i < std::min(walked.size(), both.size()); ++i) apart += walked[i] != both[i] ? 1u : 0u;
    std::printf("    face %u with both players far off, %u when one stands at the lamp, %u when both do, %zu bytes between those pictures\n", far, near, beside, apart);
    JAGE_CHECK(far == 64 && near == 512 && beside == 512 && !both.empty() && walked == both);
}

namespace {
jage::ecs::Entity add_mirror(Hall& hall, const jage::schema::Vec3& at, const jage::schema::Vec3& size, std::uint32_t every, std::uint32_t mask) {
    const auto mirror = hall.world.create<jage::scene::Transform, rn::PlanarReflectionProbe>();
    hall.world.get<jage::scene::Transform>(mirror)->position = at;
    auto& probe = *hall.world.get<rn::PlanarReflectionProbe>(mirror);
    probe.size = size;
    probe.resolution = 128;
    probe.update_interval = every;
    probe.culling_mask = mask;
    return mirror;
}
rn::RenderSettings mirror_settings() {
    auto s = hall_settings();
    s.reflection_probe_blending = s.reflection_probe_box_projection = true;
    s.local_shadow_resolution = 128;
    s.local_shadow_atlas = 2048;
    s.local_shadow_moving_interval = 1;
    return s;
}
}  // namespace

// A camera that rests for frames forgot its casters and took all of them for new when it came back; two mirrors of a frame did so to each other.
JAGE_TEST(shadows, a_mirror_drawn_every_third_frame_and_two_in_one_frame_cost_the_lamps_no_redraw) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    constexpr std::uint32_t kHidden = 1u << 28;
    Hall hall(renderer, 2, 1, 0);
    hall.world.get<rn::MeshRenderer>(hall.boxes.back())->layers = kHidden;
    const auto s = mirror_settings();
    std::string error;
    std::vector<std::uint8_t> image;
    struct Count { std::uint32_t pictures = 0; std::uint64_t views = 0; };
    const auto settled = [&] {
        const auto frames = [&](int n) { for (int i = 0; i < n; ++i) { hall.world.advance_tick(); JAGE_CHECK(renderer.render_to_image(hall.world, s, image, error)); } };
        frames(12);
        const auto pictures = renderer.planar_pictures();
        const auto views = renderer.local_shadow_views_drawn();
        frames(9);
        return Count{renderer.planar_pictures() - pictures, renderer.local_shadow_views_drawn() - views};
    };
    const auto left = add_mirror(hall, {-2, 0, -3}, {4, 0.5f, 6}, 3, ~0u);
    const Count third = settled();
    (void)add_mirror(hall, {2, 0, -3}, {4, 0.5f, 6}, 1, ~kHidden);
    hall.world.get<rn::PlanarReflectionProbe>(left)->update_interval = 1;
    const Count both = settled();
    std::printf("    9 frames at rest: %u pictures and %llu lamp views at an interval of 3, %u and %llu with two mirrors of other masks\n",
                third.pictures, static_cast<unsigned long long>(third.views), both.pictures, static_cast<unsigned long long>(both.views));
    JAGE_CHECK(third.pictures == 3 && third.views == 0);
    JAGE_CHECK(both.pictures == 18 && both.views == 0);
}

// The wall's shadow is seen in the mirrored picture: what moved while the mirror rested must be in its next one.
JAGE_TEST(shadows, a_box_moved_while_a_mirror_rests_casts_from_its_new_place_in_the_next_picture) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& renderer = *d.renderer;
    Hall hall(renderer, 1, 1, 0);
    auto& world = hall.world;
    (void)hall.box(renderer, {0, 2.5f, -5.9f}, {6, 5, 0.2f});
    const auto crate = hall.box(renderer, {-0.3f, 1.6f, -4.4f}, {0.5f, 0.5f, 0.5f});
    const auto plate = hall.box(renderer, {0, 0.01f, -4}, {6, 0.02f, 4});
    rn::GpuMaterial metal;
    metal.sampler = renderer.textures().sampler();
    metal.metallic = 1;
    metal.smoothness = 0.95f;
    renderer.bind_material(world.get_read<rn::MeshRenderer>(plate)->material.id, renderer.materials().add("test/mirror-plate", metal, "Lit", false, false));
    const auto mirror = add_mirror(hall, {0, 0.02f, -4}, {6, 0.5f, 4}, 3, ~0u);
    auto s = mirror_settings();
    std::string error;
    std::vector<std::uint8_t> image;
    // whether the frame drew the mirror
    const auto frame = [&] {
        const auto before = renderer.planar_pictures();
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, image, error));
        return renderer.planar_pictures() != before;
    };
    for (int i = 0; i < 9; ++i) (void)frame();
    bool drawn = false;
    for (int i = 0; i < 3 && !drawn; ++i) drawn = frame();
    const auto before = image;
    world.get<jage::scene::Transform>(crate)->position.x += 0.6f;
    const bool rested = !frame() && !frame();
    const bool returned = frame();
    const auto cached = image;
    s.local_shadow_cache = false;
    world.get<rn::PlanarReflectionProbe>(mirror)->update_interval = 1;
    const bool again = frame();
    std::printf("    drawn %d, rested %d, returned %d, identical %d\n", drawn, rested, returned, image == cached);
    JAGE_CHECK(drawn && rested && returned && again);
    JAGE_CHECK(!image.empty() && image == cached && before != cached);
}

JAGE_TEST(shadows, a_renderer_releasing_many_casters_takes_linear_bucket_probes) {
    for (const std::uint32_t count : {100u, 1000u, 40000u}) {
        // Count key comparisons for one successful lookup per slot in a power-of-two table.
        std::vector<std::uint32_t> lengths(std::bit_ceil(count));
        std::uint64_t probes = 0;
        for (std::uint32_t part = 0; part < count; ++part) {
            const ls::Cache::CasterKey key{17, part, 0};
            const auto bucket = ls::Cache::CasterHash{}(key) & (lengths.size() - 1);
            probes += ++lengths[bucket];
        }
        std::printf("    %u slots of one primitive: %llu bucket probes, longest chain %u\n", count,
                    static_cast<unsigned long long>(probes), *std::max_element(lengths.begin(), lengths.end()));
        JAGE_CHECK(probes <= 2u * count);
    }
}

JAGE_TEST(shadows, local_tiles_keep_their_place_and_released_buddies_merge) {
    ls::TileAllocator a;
    a.reset(1024);
    std::uint32_t x[4], y[4];
    JAGE_CHECK(a.allocate(512, x[0], y[0]) && a.allocate(256, x[1], y[1]) && a.allocate(256, x[2], y[2]) && a.allocate(512, x[3], y[3]));
    JAGE_CHECK(a.used() == 512u * 512 * 2 + 256u * 256 * 2);
    std::set<std::pair<std::uint32_t, std::uint32_t>> places;
    for (int i = 0; i < 4; ++i) places.insert({x[i], y[i]});
    JAGE_CHECK(places.size() == 4);
    // releasing one tile leaves the others where they are; its buddies merge back into one 512 block
    a.release(x[1], y[1], 256);
    a.release(x[2], y[2], 256);
    std::uint32_t bx = 0, by = 0;
    JAGE_CHECK(a.allocate(512, bx, by) && a.used() == 3u * 512 * 512);
    std::uint32_t fx = 0, fy = 0;
    JAGE_CHECK(a.allocate(256, fx, fy) && a.allocate(256, fx, fy) && a.allocate(256, fx, fy) && a.allocate(256, fx, fy) && !a.allocate(16, fx, fy) && a.used() == 1024u * 1024);
}

JAGE_TEST(shadows, the_screen_size_picks_a_power_of_two_face_and_a_small_move_keeps_it) {
    JAGE_CHECK(ls::face_for_screen(5000, 0, 1024) == 1024 && ls::face_for_screen(INFINITY, 256, 1024) == 1024);
    JAGE_CHECK(ls::face_for_screen(300, 0, 1024) == 256 && ls::face_for_screen(400, 0, 1024) == 512 && ls::face_for_screen(10, 0, 1024) == 64);
    JAGE_CHECK(ls::face_for_screen(400, 0, 256) == 256 && ls::face_for_screen(3, 0, 32) == 32);
    // within 0.75 octaves of the current face the face holds; past it the nearest power of two
    JAGE_CHECK(ls::face_for_screen(400, 256, 1024) == 256 && ls::face_for_screen(160, 256, 1024) == 256 && ls::face_for_screen(440, 256, 1024) == 512 && ls::face_for_screen(150, 256, 1024) == 128);
    const float near = ls::projected_diameter(5, 4, 0.57735f, false, 0, 1080), far = ls::projected_diameter(5, 50, 0.57735f, false, 0, 1080);
    JAGE_CHECK(std::isinf(near) && far > 180 && far < 190);
}

// A cube face's guard band: the filter's texel pairs plus one, 2 hard to 5 high, capped at an eighth of the face.
JAGE_TEST(shadows, a_cube_faces_guard_band_follows_the_filter_up_to_an_eighth_of_the_face) {
    const std::uint32_t want[3][4] = {{2, 2, 2, 2}, {2, 3, 4, 4}, {2, 3, 4, 5}};
    const std::uint32_t faces[3] = {16, 32, 128};
    bool ok = true;
    for (int f = 0; f < 3; ++f)
        for (std::uint32_t q = 0; q < 4; ++q) {
            const std::uint32_t g = ls::guard_texels(q, faces[f]);
            if (g != want[f][q]) { std::printf("    face %u, filter %u: band %u, expected %u\n", faces[f], q, g, want[f][q]); ok = false; }
        }
    JAGE_CHECK(ok && ls::guard_texels(7, 1024) == 5);
}

// The capped band at the smallest faces: a 16-texel face on high draws its 90 degrees over 12 texels, a 32-texel face over 24.
JAGE_TEST(shadows, a_small_cube_faces_texel_spans_its_inner_texels) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 1, 1, 0);
    rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    bool ok = true;
    for (const std::uint32_t face : {16u, 32u}) {
        s.local_shadow_resolution = face;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        std::uint32_t faces = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 1) continue;
            ++faces;
            const float inner = static_cast<float>(face - 2 * (face / 8));
            std::printf("    face %u (filter %u): texel %.5f, expected 2/%.0f = %.5f\n", v.size, v.filter, static_cast<double>(v.texel_world), static_cast<double>(inner), static_cast<double>(2 / inner));
            ok = ok && v.size == face && v.filter == 3 && std::fabs(v.texel_world - 2 / inner) < 1e-6f;
        }
        ok = ok && faces == 6;
    }
    JAGE_CHECK(ok);
}

JAGE_TEST(shadows, a_spot_alone_leaves_the_sun_atlas_untouched) {
    namespace rg = jage::rendergraph;
    namespace r = jage::rhi;
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 0, 0, 1);
    const auto errors = d.device->gpu_errors();
    rn::RenderSettings s = hall_settings();
    s.shadow_atlas = 256;
    s.shadow_levels = 1;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    const r::TextureHandle target = d.device->create_texture(td);
    rg::Graph graph(*d.device);
    for (int frame = 0; frame < 6; ++frame) {
        if (frame == 3 || frame == 5) {
            rn::Light& light = *hall.world.get<rn::Light>(hall.lamps.front());
            light.kind = frame == 3 ? rn::LightKind::Directional : rn::LightKind::Point;
            rn::set_reference_intensity(light, 1.0f);
            light.shadows = true;
            hall.world.advance_tick();
        }
        d.device->begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, r::ResourceState::Common, "spot-target");
        renderer.render(hall.world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        const bool compiled = graph.compile();
        JAGE_CHECK(compiled);
        if (compiled) graph.execute();
        d.device->end_frame();
        d.device->wait_idle();
        if (!compiled) break;
        const auto& data = graph.frame_data();
        const auto passes = [&](std::string_view name) {
            return std::count_if(data.passes.begin(), data.passes.end(), [&](const rg::PassStats& p) { return !p.culled && p.name == name; });
        };
        const bool imported = std::any_of(data.resources.begin(), data.resources.end(), [](const rg::ResourceStats& t) { return !t.culled && !t.transient && t.name == "shadow-atlas"; });
        const auto suns = passes("shadows"), lamps = passes("local-shadows");
        std::printf("    spot frame %d: atlas imported %d, shadows %td, local-shadows %td\n", frame + 1, imported, suns, lamps);
        JAGE_CHECK(imported && suns == (frame == 3 ? 1 : 0));
        JAGE_CHECK(d.device->gpu_errors() == errors);
        if (frame < 3) {
            JAGE_CHECK(renderer.shadow_views().size() == 1 && renderer.shadow_views().front().kind == 2);
            JAGE_CHECK(lamps == (frame == 0 ? 1 : 0) && passes("shadow-reset") == 0);
        }
        if (frame == 5) JAGE_CHECK(lamps == 1 && local_views(renderer) == 6);
        if (frame == 0 || frame == 5) {
            std::vector<float> depths;
            std::uint32_t side = 0;
            JAGE_CHECK(renderer.read_shadow_atlas(depths, side) && side == 256 && depths.size() == 256 * 256);
            JAGE_CHECK(std::all_of(depths.begin(), depths.end(), [](float depth) { return depth == 1.0f; }));
        }
    }
    graph.release();
    d.device->destroy(target);
}

// A static scene: the first frame draws every local view, the frames after it none; the image stays the same bit for bit.
JAGE_TEST(shadows, a_static_scene_draws_no_local_shadow_view_after_the_first_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 2);
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> first, later;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, first, error));
    const rn::RenderStats one = renderer.stats();
    std::printf("    frame 1: %u local views drawn of %u, %u shadow draws\n", one.local_shadow_views_rendered, local_views(renderer), one.shadow_draws);
    JAGE_CHECK(one.local_shadow_lights == 8 && one.local_shadow_views_rendered == 6u * 6 + 2 && local_views(renderer) == 38 && one.shadow_draws > 0);
    std::uint32_t drawn = 0, draws = 0;
    bool same = true;
    for (int f = 0; f < 4; ++f) {
        JAGE_CHECK(renderer.render_to_image(hall.world, s, later, error));
        drawn += renderer.stats().local_shadow_views_rendered;
        draws += renderer.stats().shadow_draws;
        same = same && later == first;
    }
    std::printf("    frames 2 to 5: %u local views drawn, %u shadow draws, cached %u, image %s\n", drawn, draws, renderer.stats().local_shadow_views_cached, same ? "the same" : "changed");
    JAGE_CHECK(drawn == 0 && draws == 0 && renderer.stats().local_shadow_views_cached == 38 && same);
}

// One box moves: only the lamps whose range reaches its old or new place draw again; moved back, the image is the first frame's.
JAGE_TEST(shadows, a_moved_caster_redraws_only_the_lights_whose_range_it_touches) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 2);
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> first, moved, back;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, first, error) && renderer.render_to_image(hall.world, s, first, error));
    JAGE_CHECK(renderer.stats().local_shadow_views_rendered == 0);
    // the box beside lamp 0 moves 30 cm: in range of lamp 0 alone (4.5 m range, lamps 6 m apart)
    jage::scene::Transform* t = hall.world.get<jage::scene::Transform>(hall.boxes[0]);
    const jage::schema::Vec3 at = t->position;
    t->position.x -= 0.3f;
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, moved, error));
    std::set<std::uint32_t> lights;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0 && v.render) lights.insert(v.light);
    const std::uint32_t drawn = renderer.stats().local_shadow_views_rendered;
    // the lamps whose range meets the box's old or new box, from their records
    std::uint32_t expected = 0;
    for (const jage::ecs::Entity e : hall.lamps) {
        const jage::schema::Vec3 p = hall.world.get<jage::scene::Transform>(e)->position;
        const float range = hall.world.get<rn::Light>(e)->range;
        const float lo_x = std::min(at.x - 0.3f, t->position.x) - 0.4f, hi_x = std::max(at.x, t->position.x) + 0.4f;
        const float dx = std::max({lo_x - p.x, 0.0f, p.x - hi_x}), dy = std::max({0.0f - p.y, 0.0f, p.y - 0.8f}), dz = std::max({at.z - 0.4f - p.z, 0.0f, p.z - at.z - 0.4f});
        expected += dx * dx + dy * dy + dz * dz <= range * range ? 1u : 0u;
    }
    std::printf("    after the move: %u views of %zu lights drawn (lamps in range: %u), image %s\n", drawn, lights.size(), expected, moved == first ? "unchanged" : "changed");
    JAGE_CHECK(expected == 1 && lights.size() == 1 && drawn == 6 && moved != first);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, moved, error) && renderer.stats().local_shadow_views_rendered == 0);
    hall.world.get<jage::scene::Transform>(hall.boxes[0])->position = at;
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, back, error));
    // still moving: the lamp's moving layer draws the box, its static tiles stay
    std::printf("    moved back: %u static and %u moving views drawn, image %s the first frame's\n", renderer.stats().local_shadow_views_rendered, renderer.stats().local_shadow_views_moving,
                back == first ? "equals" : "differs from");
    JAGE_CHECK(renderer.stats().local_shadow_views_rendered == 0 && renderer.stats().local_shadow_views_moving == 6 && back == first);
}

// 64 point lights on a small atlas: every light keeps a tile until all have shrunk to the floor; only below it does one fold.
JAGE_TEST(shadows, the_budget_shrinks_every_local_light_before_one_loses_its_tile) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 8, 8, 0, 3);
    rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> px;
    s.local_shadow_atlas = 1024;  // 64 lights x 6 faces: 64 texels a face would need 1.5 M texels
    JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
    std::set<std::uint32_t> lit;
    std::uint32_t smallest = 1u << 30, largest = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0) { lit.insert(v.light); smallest = std::min(smallest, v.size); largest = std::max(largest, v.size); }
    std::printf("    atlas 1024: %zu of 64 lights with a tile, faces %u to %u, %u shrunk, %u folded\n", lit.size(), smallest, largest, renderer.stats().local_shadow_lights_shrunk, renderer.stats().lights_folded);
    JAGE_CHECK(lit.size() == 64 && renderer.stats().lights_folded == 0 && renderer.stats().local_shadow_lights_shrunk > 0 && smallest >= ls::kFloorFace);
    // 256 texels a side hold 64 x 6 faces of 16 only in part: the lights that fold are the last, and every light with a tile is at the floor
    s.local_shadow_atlas = 256;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
    lit.clear();
    largest = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0) { lit.insert(v.light); largest = std::max(largest, v.size); }
    std::printf("    atlas 256: %zu lights with a tile, largest face %u, %u folded\n", lit.size(), largest, renderer.stats().lights_folded);
    JAGE_CHECK(lit.size() == 42 && largest == ls::kFloorFace && renderer.stats().lights_folded == 22);
}

// A crate set down by every lamp every frame under a small update budget: the lights take turns, and each draws within a few frames.
JAGE_TEST(shadows, the_update_budget_spreads_redraws_and_every_light_takes_its_turn) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 4, 2, 0);
    rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
    std::uint64_t face = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0) face = std::max<std::uint64_t>(face, v.size);
    s.local_shadow_update_texels = static_cast<std::uint32_t>(6 * face * face * 2);  // two of the largest lights a frame
    std::map<std::uint32_t, std::uint32_t> since, longest;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0) since[v.light] = longest[v.light] = 0;
    std::uint32_t deferred = 0, most = 0;
    std::uint64_t peak = 0;
    bool exact = true;
    for (int f = 0; f < 12; ++f) {
        for (const jage::ecs::Entity l : hall.lamps) {
            const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(l)->position;
            (void)hall.box(renderer, {at.x - 1.0f, 0.2f + 0.01f * static_cast<float>(f), at.z - 0.8f}, {0.3f, 0.3f, 0.3f});
        }
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
        std::set<std::uint32_t> drew;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind != 0 && v.render) drew.insert(v.light);
        for (auto& [light, n] : since) { n = drew.count(light) != 0 ? 0 : n + 1; longest[light] = std::max(longest[light], n); }
        deferred += renderer.stats().local_shadow_views_deferred;
        exact = exact && renderer.stats().local_shadow_views_deferred == 6 * (since.size() - drew.size());  // every lamp has a new crate: the lights that did not draw wait, six views each
        most = std::max(most, static_cast<std::uint32_t>(drew.size()));
        peak = std::max(peak, renderer.stats().local_shadow_texels_rendered);
    }
    std::uint32_t wait = 0;
    for (const auto& [light, n] : longest) wait = std::max(wait, n);
    std::printf("    12 frames, a crate set down by every lamp: at most %u of %zu lights and %llu of %u budget texels a frame, %u views waited, the longest wait %u frames\n", most, since.size(),
                static_cast<unsigned long long>(peak), s.local_shadow_update_texels, deferred, wait);
    JAGE_CHECK(peak <= s.local_shadow_update_texels && most < since.size() && deferred > 0 && exact && wait <= 3);
}

namespace {
// The static local views drawn in the last frame and the lights they belong to, and the moving layers' views drawn.
struct Drawn { std::uint32_t views = 0, moving = 0; std::set<std::uint32_t> lights; };
Drawn drawn_views(const rn::Renderer& r) {
    Drawn d;
    for (const rn::ShadowView& v : r.shadow_views()) {
        if (v.kind == 0 || !v.render) continue;
        if (v.layer == 2) { ++d.moving; continue; }
        ++d.views;
        d.lights.insert(v.light);
    }
    return d;
}
// Renders twice so the cache stands, then applies `change` and renders once: what that frame drew.
template <typename F> Drawn after(rn::Renderer& renderer, Hall& hall, const rn::RenderSettings& s, F&& change) {
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    JAGE_CHECK(drawn_views(renderer).views == 0);
    change();
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    return drawn_views(renderer);
}
}  // namespace

// A lamp moved or given another range, a spot turned or given another angle: that light draws again, no other.
JAGE_TEST(shadows, a_light_moved_turned_or_reshaped_redraws_only_itself) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 2);
    const rn::RenderSettings s = hall_settings();
    const jage::ecs::Entity lamp = hall.lamps[0], other = hall.lamps[1], spot = hall.lamps[6];
    const Drawn moved = after(renderer, hall, s, [&] { hall.world.get<jage::scene::Transform>(lamp)->position.y += 0.1f; });
    const Drawn ranged = after(renderer, hall, s, [&] { hall.world.get<rn::Light>(other)->range = 4.0f; });
    const Drawn turned = after(renderer, hall, s, [&] { hall.world.get<jage::scene::Transform>(spot)->rotation = rn::quat_from_euler_degrees(-80, 0, 0); });
    const Drawn angled = after(renderer, hall, s, [&] { hall.world.get<rn::Light>(spot)->spot_angle = 50; });
    std::printf("    lamp moved: %u views of %zu lights; range: %u of %zu; spot turned: %u of %zu; angle: %u of %zu\n", moved.views, moved.lights.size(), ranged.views, ranged.lights.size(),
                turned.views, turned.lights.size(), angled.views, angled.lights.size());
    JAGE_CHECK(moved.views == 6 && moved.lights.size() == 1 && ranged.views == 6 && ranged.lights.size() == 1);
    JAGE_CHECK(turned.views == 1 && turned.lights.size() == 1 && angled.views == 1 && angled.lights.size() == 1);
}

// A caster created in a lamp's range, and destroyed again: the lamp draws again both times.
JAGE_TEST(shadows, a_caster_created_or_destroyed_in_range_redraws_its_lamp) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const rn::RenderSettings s = hall_settings();
    const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    jage::ecs::Entity box;
    const Drawn created = after(renderer, hall, s, [&] { box = hall.box(renderer, {at.x - 0.8f, 0.3f, at.z}, {0.4f, 0.6f, 0.4f}); });
    const Drawn destroyed = after(renderer, hall, s, [&] { hall.world.destroy(box); });
    std::printf("    created: %u views of %zu lights; destroyed: %u views of %zu lights\n", created.views, created.lights.size(), destroyed.views, destroyed.lights.size());
    JAGE_CHECK(created.views == 6 && created.lights.size() == 1 && destroyed.views == 6 && destroyed.lights.size() == 1);
}

// Caster inputs no world matrix shows: the dissolve's user value, a vertex-only edit of a runtime mesh (same mesh index and key, other
// geometry) and a material key bound to another record, each on a caster at rest: its lamp redraws the static tiles in that frame.
JAGE_TEST(shadows, a_casters_user_value_mesh_binding_and_material_record_redraw_its_lamp) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const rn::RenderSettings s = hall_settings();
    // the first box dissolves by its user value (a fade material): the value changes its shadow's texels
    rn::GpuMaterial fade;
    fade.sampler = renderer.textures().sampler();
    fade.base_color[0] = fade.base_color[1] = fade.base_color[2] = 0.6f;
    fade.flags = rn::kUserValueFade;
    const std::uint32_t fading = renderer.materials().add("test/local-shadow-fade", fade, "Lit", false, false);
    renderer.bind_material(581960, fading);
    hall.world.get<rn::MeshRenderer>(hall.boxes[0])->material.id = 581960;
    JAGE_CHECK(hall.world.add(hall.boxes[0], jage::ecs::type_id<rn::RendererUserValue>()));
    hall.world.advance_tick();
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = 0.3f;
    const std::uint32_t other = renderer.materials().add("test/local-shadow-other", m, "Lit", false, false);
    const Drawn valued = after(renderer, hall, s, [&] { hall.world.get<rn::RendererUserValue>(hall.boxes[0])->value = 128; });
    // a runtime mesh box beside the lamp, whose vertices are edited in place
    const std::uint64_t runtime = renderer.create_mesh("local-shadow-runtime-box");
    const jage::assets::MeshPrimitive box = rn::make_cube(1);
    std::vector<jage::schema::Vec3> corners(box.positions.size());
    for (std::size_t v = 0; v < corners.size(); ++v) corners[v] = {box.positions[v].x * 0.6f, box.positions[v].y * 0.6f + 0.3f, box.positions[v].z * 0.6f};
    rn::DynamicMesh& dm = *renderer.dynamic_mesh(runtime);
    JAGE_CHECK(dm.set_positions(corners) && dm.set_indices(box.indices));
    const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    const jage::ecs::Entity edited = hall.box(renderer, {at.x - 0.9f, 0, at.z - 0.9f}, {1, 1, 1});
    hall.world.get<rn::MeshRenderer>(edited)->mesh.id = runtime;
    hall.world.advance_tick();
    const Drawn rebound = after(renderer, hall, s, [&] { for (jage::schema::Vec3& c : corners) c.y *= 2.0f; JAGE_CHECK(dm.set_positions(corners)); });
    // a hall of its own with every box at rest; the first lamp, whose moving layer the atlas holds without growing (the nearest lamp's would not)
    Hall rest(renderer, 3, 2, 0);
    const rn::MeshRenderer mr = *rest.world.get<rn::MeshRenderer>(rest.boxes[0]);
    const Drawn recorded = after(renderer, rest, s, [&] { renderer.bind_material(mr.material.id, other); });
    std::printf("    user value: %u views; a runtime mesh's vertices edited: %u views; material key of a box at rest on another record: %u static views of %zu lights\n", valued.views,
                rebound.views, recorded.views, recorded.lights.size());
    JAGE_CHECK(valued.views == 6 && rebound.views == 6 && recorded.views == 6 && recorded.lights.size() == 1);
}

// A lamp whose shadows are off while a crate in its range moves: when they are on again its tiles draw again.
JAGE_TEST(shadows, a_lamp_that_returns_after_being_unlisted_redraws) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    const Drawn off = after(renderer, hall, s, [&] { hall.world.get<rn::Light>(hall.lamps[0])->shadows = false; });
    hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.3f;
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    hall.world.get<rn::Light>(hall.lamps[0])->shadows = true;
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const Drawn back = drawn_views(renderer);
    // the same world with every tile drawn anew (the cache off), and the same hall from a renderer that never cached it, at its second frame
    rn::RenderSettings uncached_settings = s;
    uncached_settings.local_shadow_cache = false;
    std::vector<std::uint8_t> uncached, fresh_image;
    JAGE_CHECK(renderer.render_to_image(hall.world, uncached_settings, uncached, error));
    rn::Renderer fresh(*d.device);
    JAGE_CHECK(fresh.init(error));
    Hall twin(fresh, 3, 2, 0);
    twin.world.get<jage::scene::Transform>(twin.boxes[0])->position = hall.world.get<jage::scene::Transform>(hall.boxes[0])->position;
    twin.world.advance_tick();
    JAGE_CHECK(fresh.render_to_image(twin.world, s, fresh_image, error) && fresh.render_to_image(twin.world, s, fresh_image, error));
    std::printf("    shadows off: %u views; back on after its crate moved: %u views of %zu lights, image %s the uncached frame, %s a fresh renderer's\n", off.views, back.views, back.lights.size(),
                uncached == img ? "equals" : "differs from", fresh_image == img ? "equals" : "differs from");
    JAGE_CHECK(off.views == 0 && back.views == 6 && back.lights.size() == 1 && uncached == img && fresh_image == img);
}

// A draw_mesh caster under a lamp for one frame: the lamp's moving layer draws it; the frame after the layer is gone and the image is the first.
JAGE_TEST(shadows, a_drawn_caster_that_stops_leaves_no_shadow_behind) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> first, with, gone;
    const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    renderer.bind_mesh(581901, hall.cube);
    renderer.bind_material(581902, hall.material);
    rn::DrawParams p;
    p.mesh = 581901; p.material = 581902;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, first, error) && renderer.render_to_image(hall.world, s, first, error));
    renderer.draw_mesh(p, rn::Mat4::trs({at.x - 0.8f, 0.4f, at.z}, {}, {0.5f, 0.8f, 0.5f}));
    JAGE_CHECK(renderer.render_to_image(hall.world, s, with, error));
    const Drawn drawn = drawn_views(renderer);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, gone, error));
    const Drawn after_it = drawn_views(renderer);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, gone, error));
    std::printf("    drawn caster: %u static and %u moving views; the frame after: %u and %u; image after %s the first\n", drawn.views, drawn.moving, after_it.views, after_it.moving, gone == first ? "equals" : "differs from");
    JAGE_CHECK(drawn.views == 0 && drawn.moving == 6 && after_it.views == 0 && after_it.moving == 0 && with != first && gone == first);
}

namespace {
// The hall's box on one joint, `reach` metres along x from where its entity stands.
struct SkinnedBox {
    rn::Renderer& renderer;
    jage::ecs::Entity body;
    float reach = 0;
    SkinnedBox(rn::Renderer& r, Hall& hall, const jage::schema::Vec3& at) : renderer(r) {
        jage::assets::MeshBlob blob;
        jage::assets::LodLevel lod;
        lod.mesh = rn::make_cube(1);
        lod.mesh.joints.assign(lod.mesh.positions.size() * 4, 0);
        lod.mesh.weights.assign(lod.mesh.positions.size() * 4, 0.0f);
        for (std::size_t v = 0; v < lod.mesh.positions.size(); ++v) lod.mesh.weights[v * 4] = 1.0f;
        blob.lods.push_back(std::move(lod));
        const jage::assets::Mat4 inverse_bind[1] = {};
        renderer.bind_mesh(581950, hall.cube);
        JAGE_CHECK(renderer.bind_skin(581950, blob, inverse_bind));
        renderer.set_pose_source([this](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) { if (bones.empty()) return false; bones[0] = rn::Mat4::translation(reach, 0, 0); return true; });
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::SkinnedMesh>()};
        body = hall.world.create(types);
        hall.world.get<jage::scene::Transform>(body)->position = at;
        hall.world.get<rn::MeshRenderer>(body)->mesh.id = 581950;
        hall.world.get<rn::MeshRenderer>(body)->material.id = hall.world.get<rn::MeshRenderer>(hall.boxes[0])->material.id;
        hall.world.advance_tick();
    }
    ~SkinnedBox() { renderer.set_pose_source({}); }
    SkinnedBox(const SkinnedBox&) = delete;
    SkinnedBox& operator=(const SkinnedBox&) = delete;
};
}  // namespace

// A skinned caster in one lamp's range: while its pose stands that lamp draws no view after the second frame, each other pose draws the moving six.
JAGE_TEST(shadows, a_skinned_caster_redraws_its_lamp_only_while_its_pose_changes) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const jage::schema::Vec3 lamp = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    SkinnedBox box(renderer, hall, {lamp.x - 1.5f, 0.5f, lamp.z});
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    std::uint32_t standing = 0, moving = 0;
    for (int f = 0; f < 5; ++f) { JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error)); const Drawn v = drawn_views(renderer); standing += v.views + v.moving; }
    for (int f = 0; f < 3; ++f) { box.reach += 0.1f; JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error)); moving += drawn_views(renderer).moving; }
    std::printf("    5 frames of one pose: %u local views drawn; 3 frames of a new pose each: %u moving views\n", standing, moving);
    JAGE_CHECK(standing == 0 && moving == 3 * 6);
}

// A static hall with a realtime probe that captures every frame: after the first frame neither the main view nor the captures draw a local view.
JAGE_TEST(shadows, a_static_hall_with_an_every_frame_probe_draws_no_local_view_after_the_first_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const jage::ecs::Entity probe = hall.world.create(pt);
    hall.world.get<jage::scene::Transform>(probe)->position = {0, 1, -3};
    rn::ReflectionProbe* rp = hall.world.get<rn::ReflectionProbe>(probe);
    rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame; rp->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; rp->resolution = 16;
    hall.world.advance_tick();
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const std::uint64_t first = renderer.local_shadow_views_drawn();
    for (int f = 0; f < 4; ++f) JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    jage::assets::Image faces;
    JAGE_CHECK(renderer.capture_reflection_probe(hall.world, s, probe.id(), faces, error) && renderer.render_to_image(hall.world, s, img, error));
    std::printf("    first frame: %llu local views; frames 2 to 5 with their captures, one capture more and a frame: %llu more\n", static_cast<unsigned long long>(first),
                static_cast<unsigned long long>(renderer.local_shadow_views_drawn() - first));
    JAGE_CHECK(first >= 36 && renderer.local_shadow_views_drawn() == first);
}

// A skinned caster whose bone moves 3 m into a second lamp's range: that lamp's moving layer draws every frame while the posed box is in its range.
JAGE_TEST(shadows, a_skinned_bone_moving_into_a_lamps_range_redraws_it_every_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    const jage::schema::Vec3 lamp0 = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position, lamp1 = hall.world.get<jage::scene::Transform>(hall.lamps[1])->position;
    SkinnedBox box(renderer, hall, {lamp0.x - 1.5f, 0.5f, lamp0.z});
    const rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    // the second lamp's moving views by their light's position
    auto lamp1_drawn = [&] { std::uint32_t n = 0; for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 1 && v.render && v.layer == 2 && std::fabs(v.sphere_centre.x - lamp1.x) < 1e-3f && std::fabs(v.sphere_centre.z - lamp1.z) < 1e-3f) ++n; return n; };
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    const std::uint32_t before = lamp1_drawn();
    std::uint32_t frames_in_range = 0, frames_drawn = 0;
    for (int f = 1; f <= 10; ++f) {
        box.reach = 0.4f * static_cast<float>(f);  // 4 m: the posed box ends 2.5 m from the second lamp, within its 4.5 m
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        const float near_x = lamp0.x - 1.5f + box.reach + 0.5f;
        const float dx = std::max(lamp1.x - near_x, 0.0f), dy = lamp1.y - 1.0f;
        if (dx * dx + dy * dy <= 4.5f * 4.5f) { ++frames_in_range; frames_drawn += lamp1_drawn() == 6 ? 1u : 0u; }
    }
    std::printf("    the second lamp: %u views before the bone moves; %u of %u frames with the posed box in its range drew its six views\n", before, frames_drawn, frames_in_range);
    JAGE_CHECK(before == 0 && frames_in_range >= 3 && frames_drawn == frames_in_range);
}

// An indirect caster (a shader graph reading a draw buffer) under a lamp for some frames, then gone, on the GPU cull stage in every frame
// (one lamp: six static and six moving views): indirect draws go to its moving layer; the frame after the last draw the layer is gone.
JAGE_TEST(shadows, an_indirect_caster_that_stops_leaves_no_shadow_behind_on_the_gpu_cull_stage) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    if (rn::refusal_test::skips(renderer.device(), "culling.stage")) return;
    Hall hall(renderer, 1, 1, 0);  // six static and six moving views: the GPU stage takes at most sixteen
    namespace sg = jage::shadergraph;
    const sg::Graph g = sg::new_graph("local-shadow-test/lit", sg::TargetMaterial::Lit);
    jage::core::json::Value material = sg::default_material(g, "local-shadow-test/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "local-shadow-test/lit", g, "local-shadow-test/lit", material, none, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && graph != 0xFFFFFFFFu);
    renderer.bind_mesh(581971, hall.cube);
    renderer.bind_material(581972, graph);
    const std::uint64_t buffer = renderer.create_draw_buffer("local-shadow-indirect", 1, 16);
    rn::DrawParams p;
    p.mesh = 581971; p.material = 581972;
    const jage::schema::Vec3 lamp = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    p.has_bounds = true;  // its box: the first lamp's range alone
    p.bounds_min = {lamp.x - 1.1f, 0, lamp.z - 0.3f}; p.bounds_max = {lamp.x - 0.5f, 1, lamp.z + 0.3f};
    const rn::IndirectCommand command{0, 1, 0, 0, 0};
    const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    rn::RenderSettings s = hall_settings();
    s.cull_stage = rn::CullStage::Gpu;
    std::string error;
    std::vector<std::uint8_t> first, with, gone;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, first, error) && renderer.render_to_image(hall.world, s, first, error));
    bool gpu = renderer.stats().gpu_shadow_cull;
    std::uint32_t moving = 0;
    for (int f = 0; f < 3; ++f) {
        JAGE_CHECK(buffer != 0 && renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1), rn::Mat4::trs({at.x - 0.8f, 0.5f, at.z}, {}, {0.5f, 1.0f, 0.5f})));
        JAGE_CHECK(renderer.render_to_image(hall.world, s, with, error));
        gpu = gpu && renderer.stats().gpu_shadow_cull;
        moving += drawn_views(renderer).moving;
    }
    JAGE_CHECK(renderer.render_to_image(hall.world, s, gone, error));
    gpu = gpu && renderer.stats().gpu_shadow_cull;
    const Drawn after_it = drawn_views(renderer);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, gone, error));
    std::printf("    indirect caster drawn three frames (%u moving views), then gone: the frame after draws %u static and %u moving views; image after %s the first, %s with it; shadow cull %s\n",
                moving, after_it.views, after_it.moving, gone == first ? "equals" : "differs from", with == first ? "equal" : "different", gpu ? "on the GPU in every frame" : "not always on the GPU");
    JAGE_CHECK(gpu && moving == 3 * 6 && after_it.views == 0 && after_it.moving == 0 && with != first && gone == first);
}

// A box walks past a lamp: the lamp's static tiles draw once as it leaves the casters at rest, then only its moving layer draws, which
// holds the box alone; the image equals a frame drawn without the cache; once at rest the box joins the static tiles and the layer goes.
JAGE_TEST(shadows, a_walking_box_redraws_only_the_moving_layer_and_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    rn::RenderSettings s = hall_settings();
    s.cull_stage = rn::CullStage::Cpu;  // the casters per view are counted on the CPU
    std::string error;
    std::vector<std::uint8_t> img, uncached;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    std::uint32_t static_drawn = 0, moving_drawn = 0, casters = 0, layered_frames = 0;
    bool matches = true, first_static = false;
    for (int f = 0; f < 12; ++f) {
        hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.05f;
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        const rn::RenderStats st = renderer.stats();
        if (f == 0) { first_static = st.local_shadow_views_rendered == 6; continue; }
        static_drawn += st.local_shadow_views_rendered;
        moving_drawn += st.local_shadow_views_moving;
        casters += st.shadow_casters;
        layered_frames += st.local_shadow_views_moving == 6 ? 1u : 0u;
        if (f == 6) {
            s.local_shadow_cache = false;
            JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
            s.local_shadow_cache = true;
            matches = uncached == img;
            JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        }
    }
    std::printf("    walking 11 frames: %u static views drawn, %u moving views drawn (%u frames with six), %u casters drawn, the leaving frame %s, the layered frame %s the uncached one\n",
                static_drawn, moving_drawn, layered_frames, casters, first_static ? "drew the six static views" : "did not", matches ? "equals" : "differs from");
    JAGE_CHECK(first_static && static_drawn == 0 && layered_frames == 11 && casters == 11 && matches);  // the box alone, one draw a frame
    // standing: after kRestFrames the box rests, the static tiles draw it once and the moving layer goes
    std::uint32_t rested = 0, last_moving = 1;
    for (std::uint32_t f = 0; f <= ls::kRestFrames + 1; ++f) {
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        rested += renderer.stats().local_shadow_views_rendered;
        last_moving = renderer.stats().local_shadow_views_moving;
    }
    s.local_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
    s.local_shadow_cache = true;
    std::printf("    at rest: %u static views drawn, %u moving views in the last frame, image %s the uncached frame\n", rested, last_moving, uncached == img ? "equals" : "differs from");
    JAGE_CHECK(rested == 6 && last_moving == 0 && uncached == img);
}

// A sampler rule change (a quality tier's anisotropy) moves no caster: cut-out boxes draw their static tiles again in that frame and get
// no moving layer, whose tiles would halve the faces of this full atlas; 48 frames equal those of a start under the new rule.
JAGE_TEST(shadows, a_sampler_rule_change_draws_cut_out_casters_as_a_fresh_start_does) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::vector<std::uint8_t> texels(16 * 16 * 4, 255);
    for (std::size_t i = 0; i < 256; ++i) if (((i / 4) + (i / 64)) % 2 == 0) texels[i * 4 + 3] = 0;
    jage::assets::SamplerSettings aniso;
    aniso.filter = jage::assets::TextureFilter::Trilinear;
    rn::GpuMaterial m;
    m.flags = rn::kAlphaClip;
    m.base_map = renderer.textures().add_rgba8("test/local-shadow-cut-out", 16, 16, texels, false);
    m.sampler = renderer.textures().material_sampler(aniso);
    const std::uint32_t cut_out = renderer.materials().add("test/local-shadow-cut-out", m, "Lit", false, false);
    const auto bind = [&](Hall& hall) { for (const jage::ecs::Entity e : hall.boxes) renderer.bind_material(hall.world.get_read<rn::MeshRenderer>(e)->material.id, cut_out); };
    rn::RenderSettings s = hall_settings();
    s.local_shadow_resolution = 128;  // 36 faces fill over half of the atlas
    s.local_shadow_atlas = 1024;
    s.anisotropic_filtering = jage::assets::AnisotropicFiltering::Enable;
    std::string error;
    std::vector<std::uint8_t> img, fresh;
    Hall hall(renderer, 3, 2, 0);
    bind(hall);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const Drawn before = drawn_views(renderer);
    s.anisotropic_filtering = jage::assets::AnisotropicFiltering::ForceEnable;
    std::vector<std::vector<std::uint8_t>> frames(48);
    std::uint32_t first = 0, later = 0, moving = 0, shrunk = 0;
    for (std::size_t f = 0; f < frames.size(); ++f) {
        JAGE_CHECK(renderer.render_to_image(hall.world, s, frames[f], error));
        const Drawn drew = drawn_views(renderer);
        (f == 0 ? first : later) += drew.views;
        moving += drew.moving;
        shrunk += renderer.stats().local_shadow_lights_shrunk;
    }
    Hall started(renderer, 3, 2, 0);
    bind(started);
    JAGE_CHECK(renderer.render_to_image(started.world, s, fresh, error));
    const auto differing = std::count_if(frames.begin(), frames.end(), [&](const std::vector<std::uint8_t>& f) { return f != fresh; });
    std::printf("    sampler rule changed: %u static views in its frame, %u in the 47 after it, %u moving views, %u lights shrunk, %d of 48 frames differ from a fresh start\n", first, later, moving, shrunk,
                static_cast<int>(differing));
    JAGE_CHECK(before.views == 0 && before.moving == 0 && first == 36 && later == 0 && moving == 0 && shrunk == 0 && differing == 0);
}

// The low tier's moving layer draws every second frame.
JAGE_TEST(shadows, the_moving_layer_draws_every_n_th_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    rn::RenderSettings s = hall_settings();
    s.local_shadow_moving_interval = 2;
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    std::uint32_t drawn = 0, frames = 0;
    for (int f = 0; f < 9; ++f) {
        hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.02f;
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        if (f == 0) continue;
        drawn += renderer.stats().local_shadow_views_moving;
        ++frames;
    }
    std::printf("    %u frames moving: %u moving views drawn\n", frames, drawn);
    JAGE_CHECK(frames == 8 && drawn == 4 * 6);
}

// A level switch of a group under a lamp, on both cull stages: the lamp's static tiles draw once, then none; on the GPU stage the switch
// is seen through the camera's shadow pick of the casters in the lamp's range.
JAGE_TEST(shadows, a_lod_switch_under_a_lamp_redraws_its_static_tiles_once) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && rn::refusal_test::skips(renderer.device(), "culling.stage")) continue;
        Hall hall(renderer, 2, 1, 0);  // twelve point views: the GPU stage takes at most sixteen
        const std::uint32_t slab = renderer.meshes().add_primitive("test/local-shadow-slab", rn::make_plane(1, 1));
        const jage::ecs::TypeId group_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        const jage::ecs::Entity group = hall.world.create(group_types);
        const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
        hall.world.get<jage::scene::Transform>(group)->position = {at.x - 1.0f, 0.5f, at.z};
        rn::LodGroup* g = hall.world.get<rn::LodGroup>(group);
        g->size = 1;
        g->levels.push_back({0.001f, 0});
        g->levels.push_back({0.0001f, 0});
        for (std::uint32_t l = 0; l < 2; ++l) {
            const jage::ecs::Entity m = hall.box(renderer, {at.x - 1.0f, 0.5f, at.z}, {0.6f, 0.6f, 0.6f});
            if (l == 1) renderer.bind_mesh(hall.world.get<rn::MeshRenderer>(m)->mesh.id, slab);
            JAGE_CHECK(hall.world.add(m, jage::ecs::type_id<rn::LodMember>()));
            *hall.world.get<rn::LodMember>(m) = rn::LodMember{jage::schema::EntityRef{group.id()}, l};
        }
        // a slab at rest beside it: both levels' keys hold a caster in the lamp's views, so the GPU stage's 0 or 1 per key region stays 1
        renderer.bind_mesh(hall.world.get<rn::MeshRenderer>(hall.box(renderer, {at.x + 1.0f, 0.3f, at.z}, {0.6f, 0.6f, 0.6f}))->mesh.id, slab);
        hall.world.advance_tick();
        rn::RenderSettings s = hall_settings();
        s.cull_stage = stage;
        std::string error;
        std::vector<std::uint8_t> before, after;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, before, error) && renderer.render_to_image(hall.world, s, before, error));
        const std::uint32_t standing = renderer.stats().local_shadow_views_rendered;
        JAGE_CHECK(renderer.stats().gpu_cull == (stage == rn::CullStage::Gpu));
        // the first level now ends above the group's screen height: the second level draws
        hall.world.get<rn::LodGroup>(group)->levels[0].screen_height = 0.99f;
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, after, error));
        const std::uint32_t switched = renderer.stats().local_shadow_views_rendered;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, after, error));
        const std::uint32_t next = renderer.stats().local_shadow_views_rendered;
        std::printf("    %s stage: %u views standing, %u in the frame the level switched, %u after, image %s\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", standing, switched, next, after == before ? "unchanged" : "changed");
        JAGE_CHECK(standing == 0 && switched >= 6 && next == 0 && after != before);
    }
}

// Procedural shadow draws (terrain nodes) compare by what they draw, not by the frame buffer and offset they are read from.
JAGE_TEST(shadows, a_procedural_draw_digest_ignores_its_frame_buffer_and_offset) {
    rn::ProceduralDraw a;
    a.mesh = 3; a.material = 7; a.instance_count = 40; a.bounds_min = {-4, 0, -4}; a.bounds_max = {4, 1, 4};
    a.draw_buffer.index = 11; a.draw_buffer.generation = 1; a.draw_base = 96;
    rn::ProceduralDraw b = a;
    b.draw_buffer.index = 12; b.draw_base = 400;
    rn::ProceduralDraw c = a;
    c.instance_count = 41;
    rn::ProceduralDraw e = a;
    e.bounds_max.y = 1.5f;
    JAGE_CHECK(ls::procedural_digest(a, 0) == ls::procedural_digest(b, 0));
    JAGE_CHECK(ls::procedural_digest(a, 0) != ls::procedural_digest(c, 0) && ls::procedural_digest(a, 0) != ls::procedural_digest(e, 0));
}

// A crate set down under a lamp while a box walks there: the crate draws into the lamp's static tiles once, the walk only into its
// moving layer, and the frame equals one drawn without the cache.
JAGE_TEST(shadows, a_crate_set_down_beside_a_walking_box_draws_into_the_static_tiles_once) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img, uncached;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
    std::uint32_t before = 0, set_down = 0, after = 0, moving = 0;
    for (int f = 0; f < 10; ++f) {
        hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.05f;
        if (f == 4) (void)hall.box(renderer, {at.x - 1.2f, 0.3f, at.z - 1.0f}, {0.6f, 0.6f, 0.6f});
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        const Drawn dv = drawn_views(renderer);
        moving += dv.moving;
        if (f == 0) continue;
        if (f < 4) before += dv.views;
        else if (f == 4) set_down = dv.views;
        else after += dv.views;
    }
    s.local_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
    std::printf("    static views: %u in 3 walking frames, %u the frame the crate was set down, %u in the 5 after; %u moving views; image %s the uncached frame\n",
                before, set_down, after, moving, uncached == img ? "equals" : "differs from");
    JAGE_CHECK(before == 0 && set_down == 6 && after == 0 && moving == 10 * 6 && uncached == img);
}

namespace {
// The moving views drawn in the last frame of the point lamp at `at`.
std::uint32_t moving_at(const rn::Renderer& r, const jage::schema::Vec3& at) {
    std::uint32_t n = 0;
    for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 1 && v.render && v.layer == 2 && std::fabs(v.sphere_centre.x - at.x) < 1e-3f && std::fabs(v.sphere_centre.z - at.z) < 1e-3f ? 1u : 0u;
    return n;
}
}  // namespace

// A box walking under one lamp on the GPU cull stage (six static and six moving views, at most sixteen): the GPU culls the shadow views
// in every frame, the walk draws only the moving layer, and the last frame equals one drawn without the cache.
JAGE_TEST(shadows, a_box_walking_under_one_lamp_on_the_gpu_cull_stage_draws_only_its_moving_layer) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    if (rn::refusal_test::skips(renderer.device(), "culling.stage")) return;
    Hall hall(renderer, 1, 1, 0);
    rn::RenderSettings s = hall_settings();
    s.cull_stage = rn::CullStage::Gpu;
    std::string error;
    std::vector<std::uint8_t> img, uncached;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    bool gpu = true, first_static = false;
    std::uint32_t static_drawn = 0, moving_drawn = 0;
    for (int f = 0; f < 8; ++f) {
        hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.05f;
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
        gpu = gpu && renderer.stats().gpu_shadow_cull;
        const Drawn dv = drawn_views(renderer);
        if (f == 0) { first_static = dv.views == 6; continue; }
        static_drawn += dv.views;
        moving_drawn += dv.moving;
    }
    s.local_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
    std::printf("    7 walking frames on the GPU stage: %u static and %u moving views drawn, the leaving frame %s, shadow cull %s; the last frame %s the uncached one\n", static_drawn, moving_drawn,
                first_static ? "drew the six static views" : "did not", gpu ? "on the GPU in every frame" : "not always on the GPU", uncached == img ? "equals" : "differs from");
    JAGE_CHECK(gpu && first_static && static_drawn == 0 && moving_drawn == 7 * 6 && uncached == img);
}

// The low tier's interval of 2: a moving layer draws in the frame it is placed whatever the frame's parity (two lamps get theirs in two
// frames in a row, one of them odd) with no static tile drawn, and the frame equals one drawn without the cache.
JAGE_TEST(shadows, a_moving_layer_placed_in_any_frame_draws_in_it_at_interval_two) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 3, 2, 0);
    rn::RenderSettings s = hall_settings();
    s.local_shadow_moving_interval = 2;
    std::string error;
    std::vector<std::uint8_t> img, uncached;
    const jage::schema::Vec3 a = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position, b = hall.world.get<jage::scene::Transform>(hall.lamps[1])->position;
    renderer.bind_mesh(581911, hall.cube);
    renderer.bind_material(581912, hall.material);
    rn::DrawParams p;
    p.mesh = 581911; p.material = 581912;
    const auto under = [&](const jage::schema::Vec3& at) { renderer.draw_mesh(p, rn::Mat4::trs({at.x - 0.8f, 0.4f, at.z}, {}, {0.5f, 0.8f, 0.5f})); };
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    // both layers once, then gone: the atlas keeps the side they grew it to, so placing them again draws no static tile
    under(a);
    under(b);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    under(a);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const std::uint32_t first = moving_at(renderer, a), first_static = renderer.stats().local_shadow_views_rendered;
    under(a);
    under(b);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const std::uint32_t second = moving_at(renderer, b), kept = moving_at(renderer, a), second_static = renderer.stats().local_shadow_views_rendered;
    s.local_shadow_cache = false;
    under(a);
    under(b);
    JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
    std::printf("    interval 2: the first lamp's layer placed: %u views drawn (%u static); the next frame the second lamp's placed: %u drawn, the first lamp's %u (%u static); image %s the uncached frame\n",
                first, first_static, second, kept, second_static, uncached == img ? "equals" : "differs from");
    JAGE_CHECK(first == 6 && second == 6 && first_static == 0 && second_static == 0 && uncached == img);
}

// The low tier's interval of 2 with a probe capturing every frame before the frame camera: the capture's draw of the moving layer is not
// the frame camera's, so the frame camera draws the layer in every frame instead of every second one.
JAGE_TEST(shadows, a_moving_layer_a_probe_capture_drew_draws_again_in_the_frame_cameras_next_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::uint32_t drawn[2] = {0, 0};
    for (int with_probe = 0; with_probe < 2; ++with_probe) {
        Hall hall(renderer, 3, 2, 0);
        if (with_probe != 0) {
            const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
            const jage::ecs::Entity probe = hall.world.create(pt);
            hall.world.get<jage::scene::Transform>(probe)->position = {0, 1, -3};
            rn::ReflectionProbe* rp = hall.world.get<rn::ReflectionProbe>(probe);
            rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame; rp->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; rp->resolution = 16;
            hall.world.advance_tick();
        }
        rn::RenderSettings s = hall_settings();
        s.local_shadow_moving_interval = 2;
        std::string error;
        std::vector<std::uint8_t> img;
        const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(hall.lamps[0])->position;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
        for (int f = 0; f < 9; ++f) {
            hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x -= 0.02f;
            hall.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
            if (f > 0) drawn[with_probe] += moving_at(renderer, at);
        }
    }
    std::printf("    8 walking frames at interval 2: the frame camera drew %u moving views without a probe, %u with a probe capturing every frame\n", drawn[0], drawn[1]);
    JAGE_CHECK(drawn[0] == 4 * 6 && drawn[1] == 8 * 6);
}

namespace {
// A 3 m point lamp over a plate: its edges fall at x = 1.4621 in the +x face and at z = 0.6207, slanted there and across the seam with
// the down face at x = 0.8; an orthographic camera looks down at x 0.55..2.05, z -0.45..1.05, 512 pixels a metre (manual 15).
struct EdgeScene {
    jage::ecs::World world;
    jage::ecs::Entity lamp;
    static constexpr std::uint32_t kSide = 768;
    static constexpr float kLeft = 0.55f, kTop = -0.45f, kMetre = 512.0f;
    static constexpr float kLampX = -0.4f, kLampY = 1.2f, kEdgeX = 1.46207f, kEdgeZ = 0.62069f, kSeamX = 0.8f;
    explicit EdgeScene(rn::Renderer& renderer) {
        const std::uint32_t cube = renderer.meshes().add_primitive("test/edge-cube", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.8f;
        const std::uint32_t grey = renderer.materials().add("test/edge-grey", m, "Lit", false, false);
        std::uint64_t id = 582001;
        const auto box = [&](const jage::schema::Vec3& at, const jage::schema::Vec3& scale) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const jage::ecs::Entity e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            world.get<jage::scene::Transform>(e)->scale = scale;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = id++; mr->material.id = id++;
            renderer.bind_mesh(mr->mesh.id, cube);
            renderer.bind_material(mr->material.id, grey);
        };
        box({0, -0.1f, 0}, {8, 0.2f, 8});
        box({0, 0.6f, -0.35f}, {1.0f, 0.04f, 1.3f});
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        lamp = world.create(light_types);
        world.get<jage::scene::Transform>(lamp)->position = {kLampX, kLampY, 0};
        rn::Light* l = world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point; l->unit = rn::LightUnit::Lumen; l->intensity = 1000000; l->range = 3; l->shadows = true;
        // no ambient and no reflections: the frame is the lamp's light alone
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        rn::Environment* env = world.get<rn::Environment>(world.create(env_types));
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0, 0, 0, 1};
        env->reflection_intensity = 0;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        const jage::ecs::Entity cam = world.create(cam_types);
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(cam);
        eye->position = {kLeft + 0.75f, 3, kTop + 0.75f};
        eye->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Camera* c = world.get<rn::Camera>(cam);
        c->orthographic = true; c->ortho_size = 0.75f; c->msaa = 1;
        world.advance_tick();
    }
};
float world_x(float column) { return EdgeScene::kLeft + (column + 0.5f) / EdgeScene::kMetre; }
float world_z(float row) { return EdgeScene::kTop + (row + 0.5f) / EdgeScene::kMetre; }
int column_of(float x) { return static_cast<int>((x - EdgeScene::kLeft) * EdgeScene::kMetre); }
int row_of(float z) { return static_cast<int>((z - EdgeScene::kTop) * EdgeScene::kMetre); }
// Face coordinates (tangents) of a floor point: v the +x face's toward the floor, u the +x face's along z, w the down face's along z.
float face_v(float x) { return EdgeScene::kLampY / (x - EdgeScene::kLampX); }
float face_u(float x, float z) { return z / (x - EdgeScene::kLampX); }
float down_w(float z) { return z / EdgeScene::kLampY; }
// The first rising crossing of `level` along samples a(0..n-1), interpolated; -1 when there is none.
template <typename F> float crossing(int from, int to, float level, F&& at) {
    for (int i = from; i < to; ++i) {
        const float a = at(i), b = at(i + 1);
        if (a < level && b >= level) return static_cast<float>(i) + (level - a) / (b - a);
    }
    return -1;
}
// The edges at one face size in texels of the face: widths, 50 % lines against the analytic edges, stairs, the seam, and lit pixels
// below 0.98 outside the filter's reach (acne) and shadowed ones above 0.02 inside it (leak).
struct EdgeMeasure {
    std::uint32_t face = 0, filter = 0, shrunk = 0;
    float width = 0, centre = 0, along = 0, stairs = 0, slant = 0, seam = 0, seam_term = 0;
    std::uint32_t acne = 0, leak = 0;
};
EdgeMeasure measure_edges(const std::vector<float>& shadowed, const std::vector<float>& lit, const std::vector<float>& dark, const rn::ShadowView& face) {
    EdgeMeasure m;
    m.face = face.size;
    m.filter = face.filter;
    const float texel = face.texel_world, reach = 3.5f + 1;  // the high tier's tent: 3.5 texels, and one texel for the edge's place on the grid
    const int side = static_cast<int>(EdgeScene::kSide);
    std::vector<float> t(shadowed.size() / 4, 1.0f);
    for (std::size_t i = 0; i < t.size(); ++i) {
        const float full = lit[i * 4] - dark[i * 4];
        t[i] = full > 1e-6f ? (shadowed[i * 4] - dark[i * 4]) / full : 1.0f;
    }
    const auto at = [&](int x, int y) { return t[static_cast<std::size_t>(y) * EdgeScene::kSide + static_cast<std::size_t>(x)]; };
    // the straight edge, in the +x face's v
    const int x_lo = std::max(0, column_of(EdgeScene::kEdgeX - 0.3f)), x_hi = std::min(side - 2, column_of(EdgeScene::kEdgeX + 0.3f));
    int rows = 0;
    for (int y = row_of(-0.4f); y < row_of(0.4f); y += 3) {
        const auto row = [&](int x) { return at(x, y); };
        const float x10 = crossing(x_lo, x_hi, 0.1f, row), x50 = crossing(x_lo, x_hi, 0.5f, row), x90 = crossing(x_lo, x_hi, 0.9f, row);
        if (x10 < 0 || x50 < 0 || x90 < 0) { m.width = -1; break; }
        m.width += (face_v(world_x(x10)) - face_v(world_x(x90))) / texel;
        m.centre = std::max(m.centre, std::fabs(face_v(world_x(x50)) - face_v(EdgeScene::kEdgeX)) / texel);
        for (int x = x_lo; x < x_hi; ++x) m.along = std::max(m.along, std::fabs(at(x, y + 1) - at(x, y)));
        ++rows;
    }
    if (m.width > 0) m.width /= static_cast<float>(rows);
    // the slanted edge in the +x face, in its u, per column between the seam and the straight edge's penumbra
    const int z_lo = row_of(EdgeScene::kEdgeZ - 0.25f), z_hi = row_of(EdgeScene::kEdgeZ + 0.25f);
    float lo = 1e9f, hi = -1e9f;
    for (int x = column_of(EdgeScene::kSeamX + 0.05f); world_x(static_cast<float>(x)) < EdgeScene::kEdgeX - 0.3f; ++x) {
        const float z50 = crossing(z_lo, z_hi, 0.5f, [&](int y) { return at(x, y); });
        if (z50 < 0) { lo = -1e9f; break; }
        const float wx = world_x(static_cast<float>(x)), d = (face_u(wx, world_z(z50)) - face_u(wx, EdgeScene::kEdgeZ)) / texel;
        lo = std::min(lo, d); hi = std::max(hi, d);
    }
    m.stairs = hi - lo;
    m.slant = std::max(std::fabs(lo), std::fabs(hi));
    // the seam: the slanted edge's 50 % line two pixels into the down face and two into the +x face, and the term's largest step between them
    const int left = column_of(EdgeScene::kSeamX) - 2, right = column_of(EdgeScene::kSeamX) + 2;
    const float zl = crossing(z_lo, z_hi, 0.5f, [&](int y) { return at(left, y); }), zr = crossing(z_lo, z_hi, 0.5f, [&](int y) { return at(right, y); });
    m.seam = zl < 0 || zr < 0 ? 1e9f : std::fabs(down_w(world_z(zl)) - down_w(world_z(zr))) / texel;
    for (int y = z_lo; y < z_hi; ++y) m.seam_term = std::max(m.seam_term, std::fabs(at(right, y) - at(left, y)));
    // lit floor outside the filter's reach of both edges, shadow inside it
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const float wx = world_x(static_cast<float>(x)), wz = world_z(static_cast<float>(y));
            const float dx = (face_v(EdgeScene::kEdgeX) - face_v(wx)) / texel;  // texels past the straight edge, positive on the lit side
            const float dz = wx > EdgeScene::kSeamX ? (face_u(wx, wz) - face_u(wx, EdgeScene::kEdgeZ)) / texel : (down_w(wz) - down_w(EdgeScene::kEdgeZ)) / texel;
            if (dx > reach || dz > reach) m.acne += at(x, y) < 0.98f ? 1u : 0u;
            else if (dx < -reach && dz < -reach) m.leak += at(x, y) > 0.02f ? 1u : 0u;
        }
    return m;
}
// The lamp's edges at faces of 1024, 512, 256 and 128 texels: its screen size asks for 1024, the local atlas's cap gives the face.
std::vector<EdgeMeasure> edges_at_every_face_size(rn::Renderer& renderer) {
    EdgeScene scene(renderer);
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = s.height = EdgeScene::kSide;
    s.local_shadow_resolution = 1024;
    std::string error;
    std::vector<float> lit, dark, shadowed;
    rn::Light* l = scene.world.get<rn::Light>(scene.lamp);
    l->shadows = false;
    scene.world.advance_tick();
    JAGE_CHECK(renderer.render_to_float(scene.world, s, lit, error));
    const float intensity = l->intensity;
    l->intensity = 0;
    scene.world.advance_tick();
    JAGE_CHECK(renderer.render_to_float(scene.world, s, dark, error));
    l->intensity = intensity;
    l->shadows = true;
    scene.world.advance_tick();
    std::vector<EdgeMeasure> runs;
    for (const std::uint32_t face : {1024u, 512u, 256u, 128u}) {
        s.local_shadow_atlas = face * 4;  // six faces of `face` fit, six of twice it do not
        JAGE_CHECK(renderer.render_to_float(scene.world, s, shadowed, error) && renderer.render_to_float(scene.world, s, shadowed, error));
        const rn::ShadowView* plus_x = nullptr;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 1 && v.forward.x > 0.5f) plus_x = &v;
        if (plus_x == nullptr) { JAGE_CHECK(plus_x != nullptr); return runs; }
        runs.push_back(measure_edges(shadowed, lit, dark, *plus_x));
        runs.back().shrunk = renderer.stats().local_shadow_lights_shrunk;
    }
    return runs;
}
}  // namespace

// The lamp shrunk from 1024 texels a face to 512, 256 and 128 keeps the high tier's tent in face texels, its edges on the analytic ones,
// no stairs past a texel, no acne outside the tent's reach and the plate's shadow whole inside it.
JAGE_TEST(shadows, a_point_lamps_shrunk_faces_keep_the_tiers_tent_in_face_texels_and_the_plates_whole_shadow) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    const std::vector<EdgeMeasure> runs = edges_at_every_face_size(*d.renderer);
    bool ok = runs.size() == 4;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        const EdgeMeasure& m = runs[i];
        std::printf("    face %4u (filter %u, %u shrunk): straight edge %.2f texels wide (tent 3.87), 50 %% line %.2f texels off, row step %.2f/255; slanted edge stairs %.2f texels, %.2f off; %u acne, %u leak pixels\n",
                    m.face, m.filter, m.shrunk, static_cast<double>(m.width), static_cast<double>(m.centre), static_cast<double>(m.along * 255), static_cast<double>(m.stairs), static_cast<double>(m.slant), m.acne, m.leak);
        ok = ok && m.face == 1024u >> i && m.filter == 3 && m.shrunk == (i == 0 ? 0u : 1u) && std::fabs(m.width / 3.87f - 1) <= 0.15f && m.centre <= 0.6f && m.along <= 2.0f / 255 && m.stairs <= 1.0f && m.slant <= 1.0f && m.acne == 0 && m.leak == 0;
    }
    JAGE_CHECK(ok);
}

// The slanted edge crosses the down and +x faces' seam without a step at every face size: the guard band gives the taps beside the seam
// the scene; each face's own grid leaves the 50 % lines within 0.25 to 0.75 texels and the term's step within 10 to 40/255 by face size.
JAGE_TEST(shadows, a_point_lamps_edge_crosses_a_cube_seam_without_a_step_at_every_face_size) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    const std::vector<EdgeMeasure> runs = edges_at_every_face_size(*d.renderer);
    // per face of 1024, 512, 256 and 128: the larger faces' bounds keep their measured margin
    constexpr float kSeamTexels[4] = {0.25f, 0.25f, 0.75f, 0.75f}, kSeamTerm[4] = {16, 10, 40, 40};
    bool ok = runs.size() == 4;
    for (const EdgeMeasure& m : runs) {
        std::printf("    face %4u: the 50 %% lines beside the seam %.3f texels apart, the term's largest step across it %.1f/255\n", m.face, static_cast<double>(m.seam), static_cast<double>(m.seam_term * 255));
        const std::size_t k = static_cast<std::size_t>(std::countr_zero(1024u / std::max(m.face, 1u)));
        ok = ok && k < 4 && m.seam <= kSeamTexels[k] && m.seam_term <= kSeamTerm[k] / 255;
    }
    JAGE_CHECK(ok);
}

// A lamp's filter sets its cube faces' guard band: a change of the filter draws the faces again, and the frame equals one drawn without the cache.
JAGE_TEST(shadows, a_lamps_filter_change_draws_its_faces_again) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 1, 1, 0);
    rn::RenderSettings s = hall_settings();
    std::string error;
    std::vector<std::uint8_t> img, uncached;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error) && renderer.render_to_image(hall.world, s, img, error));
    const std::uint32_t warm = renderer.stats().local_shadow_views_rendered;
    hall.world.get<rn::Light>(hall.lamps[0])->soft_shadow_quality = 1;
    hall.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(hall.world, s, img, error));
    const std::uint32_t changed = renderer.stats().local_shadow_views_rendered;
    s.local_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(hall.world, s, uncached, error));
    std::printf("    warm frame %u views drawn, the frame the filter went from high to low %u; it %s the uncached frame\n", warm, changed, img == uncached ? "equals" : "differs from");
    JAGE_CHECK(warm == 0 && changed == 6 && img == uncached);
}

namespace {
rn::RenderSettings tier_hall_settings(const char* tier) {
    rn::RenderSettings s = hall_settings();
    // the test scene's settings draw faces of at most 256; a tier's caps come from the engine's defaults under its preset
    const rn::RenderSettings defaults;
    s.local_shadow_resolution = defaults.local_shadow_resolution;
    s.local_shadow_atlas = defaults.local_shadow_atlas;
    s.local_shadow_update_texels = defaults.local_shadow_update_texels;
    s.local_shadow_moving_interval = defaults.local_shadow_moving_interval;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::quality_preset(tier), s, issues);
    s.width = 320; s.height = 180; s.render_scale = 1;
    return s;
}
const rn::LocalShadowLightState* light_state(const rn::LocalShadowState& st, jage::ecs::Entity e) {
    for (const rn::LocalShadowLightState& l : st.lights) if (l.entity == e.id()) return &l;
    return nullptr;
}
}  // namespace

// Each tier's caps hold: a spot the camera stands in gets the tier's face; a point lamp gets the largest face whose six tiles fit the tier's atlas;
// the moving layer draws every frame on high and medium and every second frame on low; a frame redraws dirty lamps within the update budget.
JAGE_TEST(shadows, each_tiers_local_shadows_hold_its_face_cap_update_budget_and_moving_interval) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::string error;
    std::vector<std::uint8_t> px;
    for (const char* tier : {"high", "medium", "low"}) {
        const rn::RenderSettings s = tier_hall_settings(tier);
        const std::uint32_t cap = s.local_shadow_resolution;
        std::uint32_t point_face = cap;
        while (6ull * point_face * point_face > static_cast<std::uint64_t>(s.local_shadow_atlas) * s.local_shadow_atlas) point_face /= 2;
        // a spot over the camera: its face is the tier's cap; the frame after keeps it
        {
            Hall spot(renderer, 0, 0, 1);
            JAGE_CHECK(renderer.render_to_image(spot.world, s, px, error));
            rn::LocalShadowState st = renderer.local_shadow_state();
            const rn::LocalShadowLightState* l = light_state(st, spot.lamps[0]);
            JAGE_CHECK(l != nullptr && l->kind == rn::LightKind::Spot && l->face == cap && l->asked == cap && l->drawn && l->faces == 1 && st.face_cap == cap && st.atlas_cap == s.local_shadow_atlas);
            JAGE_CHECK(st.update_texels == s.local_shadow_update_texels && st.moving_interval == s.local_shadow_moving_interval);
            JAGE_CHECK(renderer.render_to_image(spot.world, s, px, error));
            st = renderer.local_shadow_state();
            l = light_state(st, spot.lamps[0]);
            JAGE_CHECK(l != nullptr && !l->drawn && st.views_drawn == 0 && st.views_cached == 1);
            std::printf("    %s: spot face %u of cap %u\n", tier, l != nullptr ? l->face : 0u, cap);
        }
        // a point lamp beside the camera, then a box walking under it
        Hall hall(renderer, 1, 1, 0);
        jage::scene::Transform* eye = hall.world.get<jage::scene::Transform>(hall.camera);
        eye->position = {0, 3.4f, -1.5f};
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
        const rn::LocalShadowState st = renderer.local_shadow_state();
        const rn::LocalShadowLightState* l = light_state(st, hall.lamps[0]);
        JAGE_CHECK(l != nullptr && l->faces == 6 && l->face == point_face && l->asked == cap && l->shrunk == (point_face < cap) && st.atlas <= s.local_shadow_atlas);
        std::printf("    %s: point face %u (asked %u) in an atlas of %u of %u\n", tier, l != nullptr ? l->face : 0u, l != nullptr ? l->asked : 0u, st.atlas, st.atlas_cap);
        JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error) && renderer.stats().local_shadow_views_rendered == 0);
        std::uint32_t moving_frames = 0;
        for (int f = 0; f < 8; ++f) {
            hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x += 0.05f;
            hall.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
            moving_frames += renderer.stats().local_shadow_views_moving > 0 ? 1u : 0u;
        }
        std::printf("    %s: the moving layer drew in %u of 8 walking frames (interval %u)\n", tier, moving_frames, s.local_shadow_moving_interval);
        JAGE_CHECK(s.local_shadow_moving_interval == 1 ? moving_frames == 8 : moving_frames >= 4 && moving_frames <= 5);
    }
    // a crate set down by each of eight lamps every frame: the lamps a frame draws stay within the tier's update budget, the first always
    for (const char* tier : {"high", "medium", "low"}) {
        rn::RenderSettings s = tier_hall_settings(tier);
        s.width = 640; s.height = 360;
        Hall hall(renderer, 4, 2, 0);
        JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error) && renderer.render_to_image(hall.world, s, px, error));
        std::uint64_t texels = 0, face = 0, all = 0;
        std::uint32_t waited = 0, drawn = 0;
        for (int f = 0; f < 4; ++f) {
            for (const jage::ecs::Entity lamp : hall.lamps) {
                const jage::schema::Vec3 at = hall.world.get<jage::scene::Transform>(lamp)->position;
                (void)hall.box(renderer, {at.x - 0.8f, 0.2f, at.z - 0.5f - 0.1f * static_cast<float>(f)}, {0.3f, 0.3f, 0.3f});
            }
            hall.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(hall.world, s, px, error));
            const rn::LocalShadowState st = renderer.local_shadow_state();
            std::uint64_t area = 0;
            for (const rn::LocalShadowLightState& l : st.lights) { face = std::max<std::uint64_t>(face, l.face); area += 6ull * l.face * l.face; }
            all = std::max(all, area);
            texels = std::max(texels, st.texels_drawn);
            waited += st.views_deferred;
            drawn += st.views_drawn;
        }
        const std::uint64_t lamp = 6 * face * face;
        std::printf("    %s: faces up to %llu, %llu texels for all eight, at most %llu drawn a frame of a budget of %u, %u views drawn and %u waited in 4 frames\n", tier, static_cast<unsigned long long>(face),
                    static_cast<unsigned long long>(all), static_cast<unsigned long long>(texels), s.local_shadow_update_texels, drawn, waited);
        JAGE_CHECK(texels <= std::max<std::uint64_t>(s.local_shadow_update_texels, lamp) && drawn >= 4 * 6);
        JAGE_CHECK(all <= s.local_shadow_update_texels ? waited == 0 && drawn == 4 * 48 : waited > 0);
    }
}

// Debug view 20: the surfaces a lamp lights take its face's colour, dimmed in a frame that kept the tiles, a moving layer in magenta stripes.
JAGE_TEST(shadows, the_local_shadow_debug_view_colours_each_face_size_and_dims_the_kept_tiles) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Hall hall(renderer, 1, 1, 0);
    rn::RenderSettings s = hall_settings();
    s.debug_view = rn::kLocalShadowDebugView;
    s.post = false;
    std::string error;
    // the colour most pixels show, other than the background's
    const auto top = [](const std::vector<std::uint8_t>& img, std::uint32_t skip) {
        std::map<std::uint32_t, std::size_t> n;
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) ++n[static_cast<std::uint32_t>(img[i]) << 16 | static_cast<std::uint32_t>(img[i + 1]) << 8 | img[i + 2]];
        std::uint32_t best = 0;
        std::size_t most = 0;
        for (const auto& [c, k] : n) if (c != skip && k > most) { most = k; best = c; }
        return std::pair<std::uint32_t, std::size_t>{best, most};
    };
    const auto encode = [](const float rgb[3], float k) {
        std::uint32_t c = 0;
        for (int i = 0; i < 3; ++i) {
            const float v = std::clamp(rgb[i] * k, 0.0f, 1.0f);
            const float e = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
            c = c << 8 | static_cast<std::uint32_t>(e * 255.0f + 0.5f);
        }
        return c;
    };
    const auto near_colour = [](std::uint32_t a, std::uint32_t b) {
        for (int sh = 0; sh < 24; sh += 8) if (std::abs(static_cast<int>((a >> sh) & 255u) - static_cast<int>((b >> sh) & 255u)) > 2) return false;
        return true;
    };
    const auto count = [&](const std::vector<std::uint8_t>& img, std::uint32_t colour) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 3 < img.size(); i += 4) n += near_colour(static_cast<std::uint32_t>(img[i]) << 16 | static_cast<std::uint32_t>(img[i + 1]) << 8 | img[i + 2], colour) ? 1u : 0u;
        return n;
    };
    std::vector<std::uint8_t> drawn, kept;
    std::set<std::uint32_t> colours;
    const float grey[3] = {0.08f, 0.08f, 0.08f};
    for (const std::uint32_t cap : {256u, 128u, 64u, 32u}) {
        s.local_shadow_resolution = cap;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, drawn, error));
        const rn::LocalShadowState st = renderer.local_shadow_state();
        const std::uint32_t face = st.lights.empty() ? 0u : st.lights[0].face;
        JAGE_CHECK(renderer.render_to_image(hall.world, s, kept, error) && renderer.stats().local_shadow_views_rendered == 0);
        float rgb[3];
        rn::local_shadow_face_colour(face, rgb);
        const std::size_t an = count(drawn, encode(rgb, 1)), bn = count(kept, encode(rgb, 0.4f)), dim_in_drawn = count(drawn, encode(rgb, 0.4f));
        std::printf("    cap %u: face %u, %zu pixels of %06x when drawn, %zu of %06x when kept (%zu dim when drawn); top %06x\n", cap, face, an, encode(rgb, 1), bn, encode(rgb, 0.4f), dim_in_drawn, top(drawn, encode(grey, 1)).first);
        JAGE_CHECK(face == cap && !st.lights.empty() && st.lights[0].drawn && an > 1000 && an == bn && dim_in_drawn == 0);
        colours.insert(encode(rgb, 1));
    }
    JAGE_CHECK(colours.size() == 4);
    // a box walking under the lamp: its moving layer shows as magenta stripes, full while it draws
    std::size_t stripes = 0;
    const float magenta[3] = {1.0f, 0.2f, 0.8f};
    for (int f = 0; f < 3; ++f) {
        hall.world.get<jage::scene::Transform>(hall.boxes[0])->position.x += 0.05f;
        hall.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(hall.world, s, drawn, error));
    }
    for (std::size_t i = 0; i + 3 < drawn.size(); i += 4) stripes += near_colour(static_cast<std::uint32_t>(drawn[i]) << 16 | static_cast<std::uint32_t>(drawn[i + 1]) << 8 | drawn[i + 2], encode(magenta, 1)) ? 1u : 0u;
    std::printf("    walking box: %zu magenta pixels, %u moving views drawn\n", stripes, renderer.stats().local_shadow_views_moving);
    JAGE_CHECK(renderer.stats().local_shadow_views_moving == 6 && stripes > 500);
}

// The atlas map frames each tile in its face colour, full where it drew and dim where it kept, moving tiles in magenta.
JAGE_TEST(shadows, the_local_atlas_map_frames_each_tile_in_its_face_colour) {
    rn::LocalShadowState st;
    st.atlas = 256;
    rn::LocalShadowLightState a, b;
    a.face = 64; a.faces = 1; a.drawn = true; a.x[0] = 0; a.y[0] = 0;
    b.face = 32; b.faces = 1; b.drawn = false; b.x[0] = 64; b.y[0] = 0; b.moving_faces = 1; b.moving_drawn = true; b.mx[0] = 96; b.my[0] = 0;
    st.lights = {a, b};
    std::vector<float> depths(256u * 256u, 1.0f);
    std::vector<std::uint8_t> rgba;
    std::uint32_t side = 0;
    rn::local_shadow_atlas_map(st, depths, 256, 1024, rgba, side);
    const auto at = [&](std::uint32_t x, std::uint32_t y, std::size_t c) { return static_cast<int>(rgba[(static_cast<std::size_t>(y) * side + x) * 4 + c]); };
    float ca[3], cb[3];
    rn::local_shadow_face_colour(64, ca);
    rn::local_shadow_face_colour(32, cb);
    JAGE_CHECK(side == 256 && rgba.size() == 256u * 256u * 4);
    JAGE_CHECK(at(0, 10, 0) == static_cast<int>(ca[0] * 255 + 0.5f) && at(0, 10, 1) == static_cast<int>(ca[1] * 255 + 0.5f));  // drawn: full
    JAGE_CHECK(at(64, 10, 0) == static_cast<int>(cb[0] * 0.4f * 255 + 0.5f));                                                    // kept: 40 percent
    JAGE_CHECK(at(96, 10, 0) == 255 && at(96, 10, 1) == 51);                                                                     // moving and drawn: magenta
    JAGE_CHECK(at(200, 200, 2) == static_cast<int>(0.05f * 255 + 0.5f));                                                         // free
    rn::local_shadow_atlas_map(st, depths, 256, 64, rgba, side);
    JAGE_CHECK(side == 64);
    float c16[3], c1024[3], c4096[3];
    rn::local_shadow_face_colour(16, c16);
    rn::local_shadow_face_colour(1024, c1024);
    rn::local_shadow_face_colour(4096, c4096);
    JAGE_CHECK(c16[0] == 0.55f && c1024[2] == 1.0f && c1024[0] == 0.45f && c4096[1] == 1.0f);
}

// `jage local-shadows` runs in every mode at a small size: measure prints nine finite rows, each frame timed above 0 and the high tier's
// moving crate drawing local views, cost a finite line with a crate and walking, still writes the faces view; no time is bounded.
JAGE_TEST(cli, local_shadows_measure_cost_and_still_run_in_every_mode) {
    if (!jage::test::require_native_backend("the local shadows command")) return;
    jage::platform::ProcessResult res;
    const std::string_view measure[] = {"local-shadows", "measure", "--size", "160x90", "--frames", "2"};
    if (const auto dev = jage::test::try_create_native_device(); dev != nullptr && !dev->capabilities().timestamps) {
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, measure, res, 1) && res.stdout_text.find("the GPU timed 0 of 2 frames") != std::string::npos);
        std::printf("    the device has no GPU timestamps: measure and cost refuse, skipped\n");
        return;
    }
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, measure, res));
    std::set<std::string> rows;
    std::size_t start = 0;
    while (start < res.stdout_text.size()) {
        std::size_t end = res.stdout_text.find('\n', start);
        if (end == std::string::npos) end = res.stdout_text.size();
        const std::string line = res.stdout_text.substr(start, end - start);
        start = end + 1;
        char tier[16] = {}, kase[32] = {};
        double v[8] = {};
        if (std::sscanf(line.c_str(), "%15[a-z] | %31[a-z ] | %lf (%lf) | %lf | %lf (%lf) | %lf | %lf | %lf", tier, kase, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) != 10) continue;
        bool finite = true;
        for (const double x : v) finite = finite && std::isfinite(x) && x >= 0;
        JAGE_CHECK(finite && v[1] >= v[0] && v[4] >= v[3]);
        JAGE_CHECK(v[2] > 0);
        if (std::string_view(tier) == "high" && std::string_view(kase) == "one crate moving ") JAGE_CHECK(v[6] > 0);
        rows.insert(std::string(tier) + "/" + kase);
    }
    std::printf("    measure: %zu rows\n%s", rows.size(), res.stdout_text.c_str());
    JAGE_CHECK(rows.size() == 9);
    for (const char* t : {"high", "medium", "low"})
        for (const char* c : {"standing ", "one crate moving ", "camera walking "}) JAGE_CHECK(rows.contains(std::string(t) + "/" + c));
    for (const char* mode : {"--move", "--walk"}) {
        const std::string_view cost[] = {"local-shadows", "cost", "--size", "160x90", "--frames", "2", "--tier", "low", mode};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cost, res));
        const std::size_t at = res.stdout_text.find("shadow passes ");
        double shadow = -1;
        JAGE_CHECK(at != std::string::npos && std::sscanf(res.stdout_text.c_str() + at, "shadow passes %lf", &shadow) == 1 && std::isfinite(shadow) && shadow >= 0 &&
                   res.stdout_text.find("CPU ms: local shadows ") != std::string::npos && res.stdout_text.find("nan") == std::string::npos && res.stdout_text.find("inf") == std::string::npos);
    }
    const jage::test::TempDir dir("local-shadows-still");
    const std::string out = jage::platform::join(dir.path(), "faces.png");
    const std::string_view still[] = {"local-shadows", "still", "--size", "160x90", "--frames", "2", "--walk", "--debug-view", "20", "--out", out};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, still, res) && res.stdout_text.find("frame 2: 24 lights") != std::string::npos && jage::platform::exists(out));
    const std::string_view refused[] = {"local-shadows", "measure", "--tier", "low"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, refused, res, 2));
}
