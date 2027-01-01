// What shapes a local light beyond its cone (manual 15, "Light cookies", "IES profiles").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/light_functions.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "scenes/light_functions_scene.hpp"
#include "graph_fixtures.hpp"

namespace rn = jage::renderer;

namespace {
constexpr std::uint64_t kQuadrants = 3269101, kBlock = 3269102, kRamp = 3268101, kCompass = 3268102;

jage::rhi::Device* any_native() {
    static std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("light-tests", true);
    if (device && !jage::jobs::started()) jage::jobs::start();
    return device.get();
}
// A device whose shaders read cookies, nullptr where none is or textures bind by slot.
jage::rhi::Device* native() {
    jage::rhi::Device* device = any_native();
    return device != nullptr && rn::light_functions_capable(*device) ? device : nullptr;
}

// The room with the torch two metres right of the eye, so the eye sees past what stands in the beam.
struct Stage {
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::LightRoom room;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<float> px;
    const jage::schema::Vec3 torch{2.0f, 1.3f, -0.2f};
    explicit Stage(jage::rhi::Device& device = *native()) {
        renderer = std::make_unique<rn::Renderer>(device);
        std::string error;
        const bool ok = renderer->init(error) && rn::build_light_room(*renderer, world, room, error) && rn::add_light_cookie(*renderer, kQuadrants, rn::LightCookiePattern::Quadrants, 64) &&
                        rn::add_light_cookie(*renderer, kBlock, rn::LightCookiePattern::Block, 16) && rn::add_light_profile(*renderer, kRamp, rn::LightProfilePattern::Ramp) &&
                        rn::add_light_profile(*renderer, kCompass, rn::LightProfilePattern::Compass);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
        settings.width = 320; settings.height = 180; settings.msaa = 1; settings.post = false;
        world.get<jage::scene::Transform>(room.lamp)->position = torch;
        rn::Light* l = world.get<rn::Light>(room.lamp);
        l->spot_angle = 60; l->spot_blend = 0;
        world.advance_tick();
    }
    bool draw() {
        std::string error;
        const bool ok = renderer->render_to_float(world, settings, px, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok;
    }
    template <typename T> T& of(jage::ecs::Entity e) { world.advance_tick(); return *world.get<T>(e); }
    // the green of the back wall `right` and `up` metres off the torch's axis
    [[nodiscard]] float wall(float right, float up) const { return wall_of(px, right, up); }
    [[nodiscard]] float wall_of(const std::vector<float>& frame, float right, float up) const {
        return frame[rn::light_room_pixel(room, {torch.x + right, torch.y + up, room.wall}, settings.width, settings.height) * 4 + 1];
    }
};

bool near(float value, float expected, float tolerance) { return std::abs(value - expected) <= tolerance; }

// The torch as a bare point light of 700 cd: no cone, no shadow, so a profile is all that shapes it.
void bare_point(Stage& s) {
    rn::Light& l = s.of<rn::Light>(s.room.lamp);
    l.kind = rn::LightKind::Point; l.unit = rn::LightUnit::Candela; l.intensity = 700; l.shadows = false;
}
// The share the frame holds of `plain` on the wall, each printed beside what the profile states there.
bool shares(const Stage& s, const std::vector<float>& plain, const char* what, const float (*side)[2], const float* expected, int count, float scale = 1.0f) {
    bool ok = true;
    for (int i = 0; i < count; ++i) {
        const float share = s.wall(side[i][0], side[i][1]) / s.wall_of(plain, side[i][0], side[i][1]);
        std::printf("    %s, %+.1f right %+.1f up: %.4f of the plain light, the profile states %.4f\n", what, static_cast<double>(side[i][0]), static_cast<double>(side[i][1]), static_cast<double>(share), static_cast<double>(expected[i] * scale));
        ok = ok && near(share, expected[i] * scale, 0.02f * std::max(scale, 1.0f));
    }
    return ok;
}
}  // namespace

JAGE_TEST(lights, a_kind_word_names_its_second_record_and_stays_the_kind) {
    JAGE_CHECK(rn::light_function_record(0.0f) == 0 && rn::light_function_record(1.0f) == 0 && rn::light_function_record(2.0f) == 0);
    for (const std::uint32_t at : {1u, 7u, 512u, 1023u}) {
        const float word = 2.0f + static_cast<float>(at) / rn::kLightFunctionSteps;
        JAGE_CHECK(rn::light_function_record(word) == at && word > 1.5f && word < 2.5f);
    }
    JAGE_CHECK(rn::kLightTableRecords / rn::kLightFunctionSteps < 0.5f);
}

// Bug: where a build holds two light forms, a new cookie or mirror was missing in the frames until the worker had made the fuller form of every surface.
JAGE_TEST(lights, a_built_game_draws_a_cookie_and_a_mirror_in_the_frame_they_appear) {
    if (native() == nullptr) return;
    const std::string features[] = {std::string(rn::kEveryLightFeature), std::string(rn::kPlainLightsFeature)};
    std::vector<float> with, without;
    {
        Stage s;
        JAGE_CHECK(s.draw());
        without = s.px;
        s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
        JAGE_CHECK(s.draw());
        with = s.px;
    }
    for (const bool mirror : {false, true}) {
        Stage s;
        rn::Renderer& r = *s.renderer;
        r.set_listed_forms(features);
        r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        const auto leaner = [&] { return std::ranges::count_if(r.buckets(), [](const rn::Bucket& b) { return !b.undrawn && (b.debug_group & rn::kLightStages) != 0; }); };
        int frames = 0;
        do { JAGE_CHECK(s.draw()); ++frames; } while (r.step_threaded_pipelines());
        const std::ptrdiff_t before = leaner();
        JAGE_CHECK(before > 0 && s.px == without);
        if (mirror) (void)s.world.create<jage::scene::Transform, rn::PlanarReflectionProbe>();
        else s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
        s.world.advance_tick();
        JAGE_CHECK(s.draw());
        const std::ptrdiff_t after = leaner();
        std::printf("    a %s after %d frames: %td draws in the leaner form before it, %td in its first frame\n", mirror ? "mirror" : "cookie", frames, before, after);
        JAGE_CHECK(after == 0 && (mirror || s.px == with) && r.threaded_waits() == 0);
        r.set_threaded_pipelines(false);
    }
    JAGE_CHECK(with != without);
}

JAGE_TEST(lights, a_cookie_masks_the_cone_by_its_quarters_and_turns_with_the_light) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0);
    const std::vector<float> plain = s.px;
    JAGE_CHECK(s.wall_of(plain, -1, 1) > 0.0f);
    s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1 && s.renderer->stats().lights == 1);
    const float side[4][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, -1}};
    const float upright[4] = {1.0f, 0.0f, 128.0f / 255.0f, 64.0f / 255.0f};
    bool ok = true;
    for (int i = 0; i < 4; ++i) {
        const float share = s.wall(side[i][0], side[i][1]) / s.wall_of(plain, side[i][0], side[i][1]);
        std::printf("    upright, %+.0f right %+.0f up: %.4f of the plain cone, the cookie holds %.4f\n", static_cast<double>(side[i][0]), static_cast<double>(side[i][1]), static_cast<double>(share), static_cast<double>(upright[i]));
        ok = ok && near(share, upright[i], 0.02f);
    }
    JAGE_CHECK(ok);
    // a quarter turn about the beam: the cookie's top points left, each quarter moves one place on
    s.of<jage::scene::Transform>(s.room.lamp).rotation = rn::quat_from_euler_degrees(0, 0, 90);
    JAGE_CHECK(s.draw());
    const float turned[4] = {0.0f, 64.0f / 255.0f, 1.0f, 128.0f / 255.0f};
    ok = true;
    for (int i = 0; i < 4; ++i) {
        const float share = s.wall(side[i][0], side[i][1]) / s.wall_of(plain, side[i][0], side[i][1]);
        std::printf("    turned, %+.0f right %+.0f up: %.4f of the plain cone, the cookie holds %.4f\n", static_cast<double>(side[i][0]), static_cast<double>(side[i][1]), static_cast<double>(share), static_cast<double>(turned[i]));
        ok = ok && near(share, turned[i], 0.02f);
    }
    JAGE_CHECK(ok);
}

JAGE_TEST(lights, a_slab_in_the_beam_shades_the_cookie_and_carries_it) {
    if (native() == nullptr) return;
    Stage s;
    s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
    JAGE_CHECK(s.draw());
    const float open = s.wall(-1, 1);
    // halfway to the wall's upper left point, clear of the eye's line to it
    jage::scene::Transform& slab = s.of<jage::scene::Transform>(s.room.slab);
    slab.position = {s.torch.x - 0.5f, s.torch.y + 0.5f, 0.5f * (s.torch.z + s.room.wall)};
    slab.scale = {0.6f, 0.6f, 0.1f};
    JAGE_CHECK(s.draw());
    const float shaded = s.wall(-1, 1), beside = s.wall(1, -1);
    std::printf("    the wall behind the slab %.6f of %.6f in the open, the lower right quarter %.6f\n", static_cast<double>(shaded), static_cast<double>(open), static_cast<double>(beside));
    JAGE_CHECK(open > 0.0f && shaded < 0.02f * open && beside > 0.1f * open);
    // the slab's face takes the quarter of the cookie that reaches it: its upper left white, its upper right dark
    const float near_z = slab.position.z + 0.05f;
    const std::size_t lit = rn::light_room_pixel(s.room, {slab.position.x - 0.15f, slab.position.y + 0.15f, near_z}, s.settings.width, s.settings.height) * 4 + 1;
    s.of<jage::scene::Transform>(s.room.slab).position.x = s.torch.x + 0.5f;
    JAGE_CHECK(s.draw());
    const std::size_t dark = rn::light_room_pixel(s.room, {s.torch.x + 0.5f + 0.15f, slab.position.y + 0.15f, near_z}, s.settings.width, s.settings.height) * 4 + 1;
    const float masked = s.px[dark];
    s.of<jage::scene::Transform>(s.room.slab).position.x = s.torch.x - 0.5f;
    JAGE_CHECK(s.draw());
    std::printf("    the slab's face in the white quarter %.6f, in the black quarter %.6f\n", static_cast<double>(s.px[lit]), static_cast<double>(masked));
    JAGE_CHECK(s.px[lit] > 2.0f * open && masked < 0.02f * s.px[lit]);
}

JAGE_TEST(lights, a_light_without_a_cookie_draws_the_frame_of_a_renderer_that_never_had_one) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0);
    const std::vector<float> never = s.px;
    s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1 && s.px != never);
    s.of<rn::Light>(s.room.lamp).cookie.id = 0;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == never);
    // a point light has no cone to mask, and an id nothing bound leaves the cone plain
    s.of<rn::Light>(s.room.lamp).cookie.id = 3269999;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == never);
    rn::Light& l = s.of<rn::Light>(s.room.lamp);
    l.cookie.id = 0; l.kind = rn::LightKind::Point;
    JAGE_CHECK(s.draw());
    const std::vector<float> point = s.px;
    s.of<rn::Light>(s.room.lamp).cookie.id = kQuadrants;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == point);
}

JAGE_TEST(lights, the_cookies_size_is_its_side_over_the_cones_diameter) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw());
    const std::vector<float> plain = s.px;
    // 0.8 of the cone's radius to the right: outside the block's middle half at size 1, inside it at size 2
    const float right = 0.8f * 0.57735027f * (s.torch.z - s.room.wall);
    s.of<rn::Light>(s.room.lamp).cookie.id = kBlock;
    JAGE_CHECK(s.draw());
    const float outside = s.wall(right, 0) / s.wall_of(plain, right, 0), middle = s.wall(0.2f, 0.2f) / s.wall_of(plain, 0.2f, 0.2f);
    s.of<rn::Light>(s.room.lamp).cookie_size = 2;
    JAGE_CHECK(s.draw());
    const float inside = s.wall(right, 0) / s.wall_of(plain, right, 0);
    std::printf("    size 1: %.4f at 0.8 of the radius, %.4f in the middle; size 2: %.4f at 0.8\n", static_cast<double>(outside), static_cast<double>(middle), static_cast<double>(inside));
    JAGE_CHECK(outside < 0.02f && near(middle, 1.0f, 0.02f) && near(inside, 1.0f, 0.02f));
}

JAGE_TEST(lights, a_scenes_cookie_binds_from_the_project_and_a_file_that_is_no_image_is_named) {
    if (native() == nullptr) return;
    const jage::test::TempDir tmp("light-cookie-project", false);
    const std::string& folder = tmp.path();
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(folder, "light-cookie", error) && project.open(folder, error));
    const std::string assets = jage::platform::join(folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "textures")));
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/torch.png"), jage::assets::encode_png(rn::light_cookie_image(rn::LightCookiePattern::Quadrants, 64))));
    const std::vector<std::uint8_t> junk = {'n', 'o', ' ', 'i', 'm', 'a', 'g', 'e'};
    JAGE_CHECK(jage::platform::write_file(jage::platform::join(assets, "textures/broken.png"), junk));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.scan();
    const auto good = db.find_path("textures/torch.png"), bad = db.find_path("textures/broken.png");
    JAGE_CHECK(good != nullptr && bad != nullptr);
    if (good == nullptr || bad == nullptr) return;
    const auto document = [](std::uint64_t id) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        jage::scene::Document doc;
        jage::core::json::Object light;
        light.emplace_back("kind", jage::core::json::Value(std::string("Spot")));
        light.emplace_back("cookie", jage::core::json::Value(std::string(hex)));
        doc.create("torch", jage::scene::LocalId{}).components["Light"] = jage::core::json::Value(std::move(light));
        return doc;
    };
    Stage s;
    JAGE_CHECK(rn::bind_project_assets(*s.renderer, project, db, document(good->id.value), error) && s.renderer->light_cookie_bound(good->id.value));
    JAGE_CHECK(s.draw());
    const std::vector<float> plain = s.px;
    s.of<rn::Light>(s.room.lamp).cookie.id = good->id.value;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1);
    JAGE_CHECK(near(s.wall(-1, 1) / s.wall_of(plain, -1, 1), 1.0f, 0.02f) && s.wall(1, 1) < 0.02f * s.wall_of(plain, 1, 1));
    error.clear();
    JAGE_CHECK(!rn::bind_project_assets(*s.renderer, project, db, document(bad->id.value), error) && !s.renderer->light_cookie_bound(bad->id.value));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find("light cookie") != std::string::npos);
}

JAGE_TEST(lights, a_profile_scales_a_light_by_the_angle_from_its_aim_and_lumen_spreads_the_flux) {
    if (native() == nullptr) return;
    Stage s;
    bare_point(s);
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0);
    const std::vector<float> plain = s.px;
    JAGE_CHECK(s.wall_of(plain, 0, 0) > 0.0f);
    // the wall is 7.8 m ahead: 3.9 m off the aim is 26.57 degrees, where the ramp holds 1 - 26.57 / 90
    const float side[4][2] = {{0, 0}, {3.9f, 0}, {0, 3.9f}, {-3.9f, -1.0f}};
    const float ramp[4] = {1.0f, 0.7048f, 0.7048f, 0.6967f};
    s.of<rn::Light>(s.room.lamp).profile.id = kRamp;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1);
    JAGE_CHECK(shares(s, plain, "candela", side, ramp, 4));
    // Lumen: the flux over the ramp's 2 pi (1 - 2 / pi) steradian instead of over 4 pi
    s.of<rn::Light>(s.room.lamp).unit = rn::LightUnit::Lumen;
    s.of<rn::Light>(s.room.lamp).profile.id = 0;
    JAGE_CHECK(s.draw());
    const std::vector<float> lumen = s.px;
    s.of<rn::Light>(s.room.lamp).profile.id = kRamp;
    JAGE_CHECK(s.draw());
    const float spread = 2.0f / (1.0f - 2.0f / 3.14159265f);
    JAGE_CHECK(near(static_cast<float>(rn::light_profile_factor(s.of<rn::Light>(s.room.lamp), 2.0 * 3.14159265358979 * (1.0 - 2.0 / 3.14159265358979))), spread, 1e-4f));
    JAGE_CHECK(shares(s, lumen, "lumen", side, ramp, 4, spread));
    // a spot light's cookie and profile multiply: the white quarter keeps the ramp, the black one stays dark
    rn::Light& l = s.of<rn::Light>(s.room.lamp);
    l.kind = rn::LightKind::Spot; l.unit = rn::LightUnit::Candela; l.profile.id = 0;
    JAGE_CHECK(s.draw());
    const std::vector<float> cone = s.px;
    rn::Light& both = s.of<rn::Light>(s.room.lamp);
    both.profile.id = kRamp; both.cookie.id = kQuadrants;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1);
    const float quarter = 1.0f - std::atan(std::sqrt(2.0f) / 7.8f) * (180.0f / 3.14159265f) / 90.0f;
    std::printf("    cookie and profile, the white quarter %.4f of the cone (the ramp holds %.4f), the black one %.4f\n", static_cast<double>(s.wall(-1, 1) / s.wall_of(cone, -1, 1)), static_cast<double>(quarter), static_cast<double>(s.wall(1, 1) / s.wall_of(cone, 1, 1)));
    JAGE_CHECK(near(s.wall(-1, 1) / s.wall_of(cone, -1, 1), quarter, 0.02f) && s.wall(1, 1) < 0.02f * s.wall_of(cone, 1, 1));
}

JAGE_TEST(lights, a_profile_that_changes_around_the_aim_turns_with_the_light) {
    if (native() == nullptr) return;
    Stage s;
    bare_point(s);
    JAGE_CHECK(s.draw());
    const std::vector<float> plain = s.px;
    // 1 m off the aim is 7.31 degrees: the compass holds 1 - 7.31 / 30 x (1 - its share towards that side)
    const float side[4][2] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};
    const float fall = std::atan(1.0f / 7.8f) * (180.0f / 3.14159265f) / 30.0f;
    const float upright[4] = {1.0f, 1.0f - fall * 0.5f, 1.0f - fall * 0.75f, 1.0f - fall * 0.25f};
    s.of<rn::Light>(s.room.lamp).profile.id = kCompass;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1);
    JAGE_CHECK(shares(s, plain, "upright", side, upright, 4));
    // a quarter turn about the aim: the light's right points up, each side takes the share of the side before it
    s.of<jage::scene::Transform>(s.room.lamp).rotation = rn::quat_from_euler_degrees(0, 0, 90);
    JAGE_CHECK(s.draw());
    const float turned[4] = {upright[3], upright[0], upright[1], upright[2]};
    JAGE_CHECK(shares(s, plain, "turned", side, turned, 4));
    // aimed a quarter turn to the left, the wall ahead lies 90 degrees off the aim, where the compass holds nothing
    s.of<jage::scene::Transform>(s.room.lamp).rotation = rn::quat_from_euler_degrees(0, 90, 0);
    JAGE_CHECK(s.draw());
    std::printf("    aimed away: %.6f of %.6f\n", static_cast<double>(s.wall(0, 0)), static_cast<double>(s.wall_of(plain, 0, 0)));
    JAGE_CHECK(s.wall(0, 0) < 0.02f * s.wall_of(plain, 0, 0));
}

JAGE_TEST(lights, a_light_without_a_profile_draws_the_frame_of_a_renderer_that_never_had_one) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0);
    const std::vector<float> never = s.px;
    s.of<rn::Light>(s.room.lamp).profile.id = kRamp;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1 && s.px != never);
    s.of<rn::Light>(s.room.lamp).profile.id = 0;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == never);
    // an id nothing bound leaves the light as it was, and a directional light takes no profile
    s.of<rn::Light>(s.room.lamp).profile.id = 3268999;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == never);
    rn::Light& l = s.of<rn::Light>(s.room.lamp);
    l.profile.id = 0; l.kind = rn::LightKind::Directional; l.intensity = 2;
    JAGE_CHECK(s.draw());
    const std::vector<float> sun = s.px;
    s.of<rn::Light>(s.room.lamp).profile.id = kRamp;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == sun);
}

JAGE_TEST(lights, a_scenes_profile_binds_from_the_project_and_a_broken_file_is_named_with_its_line) {
    if (native() == nullptr) return;
    const jage::test::TempDir tmp("light-profile-project", false);
    const std::string& folder = tmp.path();
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(folder, "light-profile", error) && project.open(folder, error));
    const std::string assets = jage::platform::join(folder, "assets");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(assets, "lamps")));
    const std::string ramp = rn::light_profile_pattern_text(rn::LightProfilePattern::Ramp);
    std::string broken = ramp;
    broken.replace(broken.find("1000.000000"), 11, "1e999");
    JAGE_CHECK(jage::platform::write_text(jage::platform::join(assets, "lamps/ramp.IES"), ramp) && jage::platform::write_text(jage::platform::join(assets, "lamps/broken.ies"), broken));
    jage::assets::Database db(folder);
    JAGE_CHECK(db.open());
    db.scan();
    const auto good = db.find_path("lamps/ramp.IES"), bad = db.find_path("lamps/broken.ies");
    JAGE_CHECK(good != nullptr && bad != nullptr);
    if (good == nullptr || bad == nullptr) return;
    const auto document = [](std::uint64_t id) {
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(id));
        jage::scene::Document doc;
        jage::core::json::Object light;
        light.emplace_back("kind", jage::core::json::Value(std::string("Point")));
        light.emplace_back("profile", jage::core::json::Value(std::string(hex)));
        doc.create("lamp", jage::scene::LocalId{}).components["Light"] = jage::core::json::Value(std::move(light));
        return doc;
    };
    Stage s;
    bare_point(s);
    JAGE_CHECK(rn::bind_project_assets(*s.renderer, project, db, document(good->id.value), error) && s.renderer->light_profile_bound(good->id.value));
    JAGE_CHECK(s.draw());
    const std::vector<float> plain = s.px;
    s.of<rn::Light>(s.room.lamp).profile.id = good->id.value;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1);
    JAGE_CHECK(near(s.wall(0, 0) / s.wall_of(plain, 0, 0), 1.0f, 0.02f) && near(s.wall(3.9f, 0) / s.wall_of(plain, 3.9f, 0), 0.7048f, 0.02f));
    error.clear();
    JAGE_CHECK(!rn::bind_project_assets(*s.renderer, project, db, document(bad->id.value), error) && !s.renderer->light_profile_bound(bad->id.value));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find("light profile") != std::string::npos && error.find("lamps/broken.ies:9: a candela value is not a finite number") != std::string::npos);
}

// Bug: a lamp's texture was read by an index that differs inside a draw, which D3D12 and Vulkan leave undefined (manual 07, "Non-uniform resource indexing")
JAGE_TEST(lights, two_lamps_with_different_cookies_and_profiles_light_one_wall_each_with_its_own) {
    if (native() == nullptr) return;
    Stage s;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity second = s.world.create(types);
    s.of<jage::scene::Transform>(second).position = {s.torch.x - 1.5f, s.torch.y, s.torch.z};
    s.of<rn::Light>(second) = s.of<rn::Light>(s.room.lamp);
    const float bright = s.of<rn::Light>(second).intensity;
    // the first torch with four quarters of 64 texels and a profile of one column, the second with a block of 16 texels and one of 361
    const auto frame = [&](bool first, bool other) {
        rn::Light& a = s.of<rn::Light>(s.room.lamp);
        a.cookie.id = kQuadrants; a.profile.id = kRamp; a.intensity = first ? bright : 0;
        rn::Light& b = s.of<rn::Light>(second);
        b.cookie.id = kBlock; b.profile.id = kCompass; b.intensity = other ? bright : 0;
        JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 2 && s.renderer->stats().light_functions_plain == 0);
        return s.px;
    };
    const std::vector<float> both = frame(true, true), left = frame(true, false), right = frame(false, true);
    double most = 0, light = 0;
    std::size_t shared = 0;
    for (std::size_t i = 1; i < both.size(); i += 4) {
        most = std::max(most, std::abs(static_cast<double>(both[i] - left[i] - right[i])));
        light = std::max(light, static_cast<double>(both[i]));
        shared += left[i] > 0.05f * right[i] && right[i] > 0.05f * left[i] && left[i] > 0 ? 1 : 0;
    }
    std::printf("    %zu pixels take light of both, the frame is off the sum of the two alone by %.6f of %.6f at most\n", shared, most, light);
    JAGE_CHECK(shared > 1000 && light > 0 && most < 0.002 * light);
    // what each pattern alone draws is what a renderer with that one pattern draws
    Stage alone;
    rn::Light& l = alone.of<rn::Light>(alone.room.lamp);
    l.cookie.id = kQuadrants; l.profile.id = kRamp;
    JAGE_CHECK(alone.draw());
    double apart = 0;
    for (std::size_t i = 1; i < left.size(); i += 4) apart = std::max(apart, std::abs(static_cast<double>(left[i] - alone.px[i])));
    std::printf("    the first torch beside the second is off itself in a room of its own by %.6f\n", apart);
    JAGE_CHECK(apart < 0.002 * light);
}

JAGE_TEST(lights, a_cookie_code_writes_follows_its_texels) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw());
    const std::vector<float> plain = s.px;
    const std::uint64_t id = s.renderer->create_texture("torch", 16, 16, rn::TextureFormat::RGBA8, true);
    rn::RuntimeTexture* const picture = s.renderer->runtime_texture(id);
    JAGE_CHECK(picture != nullptr);
    if (picture == nullptr) return;
    const auto write = [&](float value) { return picture->set_pixels(std::vector<jage::schema::Color>(256, jage::schema::Color{value, value, value, 1})) && s.renderer->apply_texture(id); };
    JAGE_CHECK(write(1));
    s.of<rn::Light>(s.room.lamp).cookie.id = id;
    JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 1 && s.renderer->stats().light_layers_drawn == 1);
    const float white = s.wall(1, 1) / s.wall_of(plain, 1, 1);
    JAGE_CHECK(s.draw() && s.renderer->stats().light_layers_drawn == 0);
    JAGE_CHECK(write(64.0f / 255.0f) && s.draw() && s.renderer->stats().light_layers_drawn == 1);
    const float grey = s.wall(1, 1) / s.wall_of(plain, 1, 1);
    std::printf("    white leaves %.4f of the plain cone, 64 of 255 %.4f\n", static_cast<double>(white), static_cast<double>(grey));
    JAGE_CHECK(near(white, 1.0f, 0.02f) && near(grey, 64.0f / 255.0f, 0.02f));
}

// the array is bindless: only a declared read orders the lit pass after the pass that draws the layer
JAGE_TEST(lights, the_lit_pass_waits_for_the_cookies_and_profiles_it_reads) {
    if (native() == nullptr) return;
    Stage s;
    jage::rhi::Device& dev = *native();
    rn::Light& lamp = s.of<rn::Light>(s.room.lamp);
    lamp.cookie.id = kQuadrants; lamp.profile.id = kRamp;
    jage::rhi::TextureDesc td;
    td.width = s.settings.width; td.height = s.settings.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "lights-graph-target";
    const jage::rhi::TextureHandle target = dev.create_texture(td);
    JAGE_CHECK(target.valid());
    for (int frame = 0; frame < 2; ++frame) {
        jage::rendergraph::Graph graph(dev);
        s.world.advance_tick();
        dev.begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, jage::rhi::ResourceState::Common, td.name);
        s.renderer->render(s.world, graph, id, s.settings);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        const bool compiled = graph.compile();
        JAGE_CHECK(compiled);
        if (compiled) graph.execute();
        dev.end_frame();
        dev.wait_idle();
        const jage::rendergraph::FrameData& data = graph.frame_data();
        const auto lit = std::ranges::find_if(data.passes, [](const auto& p) { return !p.culled && p.name.starts_with("forward"); });
        JAGE_CHECK(lit != data.passes.end());
        for (const char* const name : {"light-cookies", "light-profiles"}) {
            const auto array = std::ranges::find_if(data.resources, [name](const auto& r) { return r.name == name; });
            JAGE_CHECK(array != data.resources.end() && array->last_pass >= static_cast<std::uint32_t>(lit - data.passes.begin()));
        }
        JAGE_CHECK(s.renderer->stats().light_layers_drawn == (frame == 0 ? 2u : 0u));
        graph.release();
    }
    dev.destroy(target);
}

JAGE_TEST(lights, the_arrays_take_their_size_from_the_textures_the_lamps_name) {
    const auto cookies = [](std::uint32_t longest, std::uint32_t count) { return rn::light_cookie_shape(longest, count); };
    JAGE_CHECK(cookies(64, 1).width == 64 && cookies(64, 1).height == 64 && cookies(64, 1).levels == 7 && cookies(64, 1).layers == 1);
    JAGE_CHECK(cookies(300, 3).width == 512 && cookies(300, 3).layers == 4 && cookies(9000, 1).width == 2048);
    // 2048 texels a side are 5.6 MB a layer: eight stay in 64 MiB, sixteen take 1024
    JAGE_CHECK(cookies(2048, 8).width == 2048 && cookies(2048, 9).width == 1024 && cookies(2048, 9).layers == 16 && cookies(2048, 5000).layers == 256 && cookies(2048, 5000).width == 256);
    JAGE_CHECK(rn::light_profile_shape(1, 1).width == 1 && rn::light_profile_shape(361, 5).width == 361 && rn::light_profile_shape(361, 5).height == 721 && rn::light_profile_shape(361, 5).layers == 8);
    JAGE_CHECK(rn::light_profile_shape(361, 5000).layers == 128 && rn::light_profile_shape(1, 5000).layers == 256);
    // a small cookie keeps its texels in the levels from its own side down
    JAGE_CHECK(rn::light_layer_first_level(512, 512) == 0 && rn::light_layer_first_level(512, 64) == 3 && rn::light_layer_first_level(512, 100) == 2 && rn::light_layer_first_level(256, 2048) == 0);
    const rn::LightLevelRead same = rn::light_level_read(64, 64, 7, 32, 32), wide = rn::light_level_read(128, 64, 8, 64, 64), bare = rn::light_level_read(256, 256, 1, 64, 64), table = rn::light_level_read(1, 721, 1, 361, 721);
    JAGE_CHECK(same.level == 1 && same.across == 1 && same.down == 1 && same.exact);
    JAGE_CHECK(wide.level == 0 && wide.across == 2 && wide.down == 1 && !wide.exact);
    JAGE_CHECK(bare.level == 0 && bare.across == 4 && bare.down == 4 && !bare.exact);
    JAGE_CHECK(table.level == 0 && table.across == 1 && table.down == 1 && table.exact);
}

// Bug: the low shader profile compiled no Lit any more, a texture chosen per light has an index that differs inside a draw (manual 07, "Non-uniform resource indexing")
JAGE_TEST(lights, the_low_shader_profile_draws_a_lamp_with_a_cookie_and_a_profile_as_the_plain_lamp) {
    jage::rhi::Device* device = any_native();
    if (!jage::test::require_graphics_device(device, "the low shader profile's lamps")) return;
    if (!rn::runs_low_profile(device->capabilities().backend)) { std::printf("%s", rn::kLowProfileSkipped); return; }
    struct Restore { std::string p; ~Restore() { jage::shaders::set_default_profile(p); } } restore{jage::shaders::default_profile()};
    jage::shaders::set_default_profile("low");
    JAGE_CHECK(!rn::light_functions_capable(*device));
    Stage s(*device);
    for (const rn::LightKind kind : {rn::LightKind::Spot, rn::LightKind::Point}) {
        for (const rn::LightUnit unit : {rn::LightUnit::Candela, rn::LightUnit::Lumen}) {
            {
                rn::Light& l = s.of<rn::Light>(s.room.lamp);
                l.kind = kind; l.unit = unit; l.intensity = unit == rn::LightUnit::Candela ? 700.0f : 8800.0f; l.cookie.id = 0; l.profile.id = 0;
            }
            JAGE_CHECK(s.draw() && s.wall(0, 0) > 0.0f);
            const std::vector<float> plain = s.px;
            rn::Light& shaped = s.of<rn::Light>(s.room.lamp);
            shaped.cookie.id = kQuadrants; shaped.profile.id = kRamp;
            JAGE_CHECK(s.draw() && s.renderer->stats().light_functions == 0 && s.px == plain);
        }
    }
}

namespace {
// Whether a frame can show the mark: without float targets it is read back from eight bits
bool shows_the_mark(const jage::rhi::Device& device) {
    if (!device.capabilities().hdr_targets) jage::test::skip("the device has no float targets, so a frame cannot hold the mark");
    return device.capabilities().hdr_targets;
}
// The four materials whose loops differ in what they leave out. `turned`: a face turned away too, which skin's transmission needs.
struct ReaderCase { const char* name; std::uint32_t material; bool turned; };
std::vector<ReaderCase> reader_cases(Stage& s) {
    rn::Renderer& r = *s.renderer;
    std::vector<std::string> issues;
    rn::DiffusionProfile profile;
    r.materials().bind_diffusion_profile("profiles/lamp.diffusion.json", profile, &r.textures());
    rn::MaterialAsset asset;
    asset.surface.base_color = {0.6f, 0.6f, 0.6f, 1};
    const auto made = [&](const char* name, const char* shader, bool skin) {
        asset.name = name; asset.shader = shader; asset.surface.skin = skin;
        asset.surface.diffusion_profile = jage::schema::intern(skin ? "profiles/lamp.diffusion.json" : "");
        return rn::add_material_asset(r.materials(), r.textures(), name, asset, {}, issues);
    };
    std::vector<ReaderCase> cases = {{"Lit", made("lamp-lit", "Lit", false), true}, {"graph", rn::test::add_graph_fixture(r, "lamp-graph", "panel", issues), true},
                                     {"Simple Lit", made("lamp-simple", "Simple Lit", false), true}, {"skin", made("lamp-skin", "Lit", true), false}};
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    s.settings.skin_scatter = rn::SkinScatterTier::Lookup;
    return cases;
}
void bind_everywhere(Stage& s, std::uint32_t material) {
    const jage::ecs::TypeId drawn[] = {jage::ecs::type_id<rn::MeshRenderer>()};
    jage::ecs::Query boxes(s.world, {.all = {drawn[0]}});
    boxes.each_chunk([&](jage::ecs::ChunkView& v) { for (const rn::MeshRenderer& m : v.get_read<rn::MeshRenderer>()) s.renderer->bind_material(m.material.id, material); });
}
void draw_reduced(Stage& s, bool reduced) {
    s.settings.low_forms = reduced;
    s.settings.sh_evaluation = reduced ? rn::ShEvaluation::PerVertex : rn::ShEvaluation::PerPixel;
}
// Of the pixels the light changes, how many hold no number once its shadow's strength is none; `vain` counts those it does not change
struct Readers { int lit = 0, read = 0, vain = 0; };
Readers readers(const std::vector<float>& dark, const std::vector<float>& open, const std::vector<float>& marked) {
    Readers n;
    for (std::size_t p = 1; p < open.size(); p += 4) {
        const bool reached = open[p] != dark[p], reads = std::isnan(marked[p]);
        n.lit += reached ? 1 : 0; n.read += reached && reads ? 1 : 0; n.vain += !reached && reads ? 1 : 0;
    }
    return n;
}
}  // namespace

// Bug: every pixel of a lamp's clusters ran the shadow's filter before range, cone and facing multiplied the light by 0. A shadow that is no number marks its readers.
JAGE_TEST(lights, a_pixel_a_lamp_does_not_light_reads_none_of_its_shadow) {
    jage::rhi::Device* device = any_native();
    if (!jage::test::require_graphics_device(device, "the lamps' unread shadows")) return;
    if (!shows_the_mark(*device)) return;
    Stage s(*device);
    for (const ReaderCase& c : reader_cases(s)) {
        bind_everywhere(s, c.material);
        // a post in the beam whose left face, seen by the eye, turns away from the torch
        jage::scene::Transform& post = s.of<jage::scene::Transform>(s.room.slab);
        post.position = {1, c.turned ? 1.0f : -20.0f, -4}; post.scale = {0.4f, 2, 2};
        for (const bool reduced : {false, true}) {
            draw_reduced(s, reduced);
            for (const rn::LightKind kind : {rn::LightKind::Spot, rn::LightKind::Point}) {
                const auto drawn_with = [&](float candela, bool shadows) {
                    rn::Light& l = s.of<rn::Light>(s.room.lamp);
                    l.kind = kind; l.unit = rn::LightUnit::Candela; l.intensity = candela; l.range = kind == rn::LightKind::Spot ? 40.0f : 5.0f;
                    l.shadows = shadows; l.shadow_strength = shadows ? std::numeric_limits<float>::quiet_NaN() : 1.0f;
                    JAGE_CHECK(s.draw());
                    return s.px;
                };
                const std::vector<float> dark = drawn_with(0, false), open = drawn_with(700, false), marked = drawn_with(700, true);
                const Readers n = readers(dark, open, marked);
                std::printf("    %s%s, %s: %d pixels lit, %d of them read the shadow, %d unlit ones read it\n", c.name, reduced ? " reduced" : "", kind == rn::LightKind::Spot ? "spot" : "point", n.lit, n.read, n.vain);
                JAGE_CHECK(n.lit > 2000 && n.read == n.lit);
                JAGE_CHECK(n.vain * 100 < n.lit);
            }
        }
    }
}

// Bug: a surface turned away from a sun ran that sun's search too. A fill that takes the main light's shadow still gets it where the main light does not shine.
JAGE_TEST(lights, a_face_turned_from_a_sun_reads_none_of_its_shadow) {
    jage::rhi::Device* device = any_native();
    if (!jage::test::require_graphics_device(device, "the suns' unread shadows")) return;
    if (!shows_the_mark(*device)) return;
    Stage s(*device);
    s.settings.sun_visibility = false;  // every fragment searches for itself
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity other = s.world.create(types);
    // the marked sun shines down and towards the eye: on the floor, never on the back wall; the other one on the wall, never on the floor
    s.of<jage::scene::Transform>(s.room.lamp).rotation = rn::quat_from_euler_degrees(-135, 0, 0);
    s.of<jage::scene::Transform>(other).rotation = rn::quat_from_euler_degrees(20, 0, 0);
    enum class Role : std::uint8_t { Main, Second, WithFill };
    for (const ReaderCase& c : reader_cases(s)) {
        bind_everywhere(s, c.material);
        for (const bool reduced : {false, true}) {
            draw_reduced(s, reduced);
            for (const Role role : {Role::Main, Role::Second, Role::WithFill}) {
                if (reduced && role == Role::Second) continue;  // the reduced lighting draws second suns without a shadow
                const auto drawn_with = [&](bool on, bool shadows) {
                    rn::Light& sun = s.of<rn::Light>(s.room.lamp);
                    sun.kind = rn::LightKind::Directional; rn::set_reference_intensity(sun, on ? 2.0f : 0.0f);
                    sun.shadows = shadows; sun.shadow_strength = shadows ? std::numeric_limits<float>::quiet_NaN() : 1.0f;
                    rn::Light& beside = s.of<rn::Light>(other);
                    beside.kind = rn::LightKind::Directional; beside.shadows = false; beside.use_main_light_shadow = role == Role::WithFill;
                    rn::set_reference_intensity(beside, role == Role::Main ? 0.0f : role == Role::Second ? 4.0f : on ? 1.0f : 0.0f);
                    JAGE_CHECK(s.draw());
                    return s.px;
                };
                const std::vector<float> dark = drawn_with(false, false), open = drawn_with(true, false), marked = drawn_with(true, true);
                const Readers n = readers(dark, open, marked);
                std::printf("    %s%s, %s: %d pixels lit, %d of them read the shadow, %d unlit ones read it\n", c.name, reduced ? " reduced" : "",
                            role == Role::Main ? "the main light" : role == Role::Second ? "a second sun" : "the main light and its fill", n.lit, n.read, n.vain);
                JAGE_CHECK(n.lit > 2000 && n.read == n.lit);
                JAGE_CHECK(!c.turned || n.vain * 100 < n.lit);
            }
        }
    }
}

// What a build and the editor ask of a document: a lamp that a target without cookies and profiles draws plain
JAGE_TEST(lights, a_document_with_a_shaped_lamp_is_found_in_its_json_and_as_it_is_loaded) {
    const auto shaped = [](std::string_view text) {
        jage::core::json::Value v;
        jage::core::json::ParseError error;
        JAGE_CHECK(jage::core::json::parse(text, v, error));
        return rn::has_shaped_lamps(v);
    };
    JAGE_CHECK(shaped(R"({"entities": [{"components": {"Light": {"kind": "Spot", "cookie": "00000000000000a1"}}}]})"));
    JAGE_CHECK(shaped(R"({"entities": [{"components": {"Light": {"profile": "00000000000000a2"}}}]})"));
    JAGE_CHECK(shaped(R"({"prefab": {"path": "prefabs/lantern", "overrides": {"3/Light/profile": "00000000000000a2"}}})"));
    // a cookie on a point light, a profile on a sun, references that name nothing and another component's field draw nothing plain
    JAGE_CHECK(!shaped(R"({"components": {"Light": {"cookie": "00000000000000a1"}}})") && !shaped(R"({"components": {"Light": {"kind": "Directional", "profile": "00000000000000a2"}}})"));
    JAGE_CHECK(!shaped(R"({"components": {"Light": {"kind": "Spot", "cookie": "", "profile": "0000000000000000"}, "Volume": {"profile": "00000000000000a2"}}})"));
    const std::vector<std::string> names{"Main", "lantern", "street", "yard"};
    JAGE_CHECK(rn::plain_lamps_text(names, "WebGPU, WebGL").starts_with("lamps in Main, lantern, street and 1 more carry a light cookie or an IES profile. Not drawn with WebGPU, WebGL:"));
}

namespace {
using RoomPixels = std::vector<std::uint8_t>;

constexpr float kCarryX = 1.05f;
float crossing_depth() { return std::sqrt(5.6f * 5.6f + 3.0f * 3.0f - kCarryX * kCarryX); }

void crowded_room(Stage& s, bool separate = false) {
    rn::QualityRequest q;
    q.tier = "low";
    s.settings = rn::resolve_quality(q).settings;
    s.settings.width = 1280;
    s.settings.height = 720;
    s.settings.scene_clipmap = rn::SceneClipmapTier::Off;
    s.settings.post = false;
    s.settings.msaa = 1;
    s.world.get<rn::Camera>(s.room.camera)->ev100 = 15;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    unsigned n = 0;
    const auto lamp = [&](jage::schema::Vec3 p, float range, float intensity, jage::schema::Color color) {
        const auto e = n == 0 ? s.room.lamp : s.world.create(types);
        if (separate) { p.x = n < 7 ? -4.0f : 4.0f; range = 3.5f; }
        ++n;
        s.world.get<jage::scene::Transform>(e)->position = p;
        auto& light = *s.world.get<rn::Light>(e);
        light.kind = rn::LightKind::Point;
        light.shadows = false;
        light.color_temperature = 0;
        light.range = range;
        light.color = color;
        rn::set_reference_intensity(light, intensity);
    };
    const jage::schema::Color warm{1, 0.6f, 0.3f, 1}, cool{0.25f, 0.6f, 1, 1};
    lamp({kCarryX, 1.6f, -6.55f}, 5.8f, 1.2f, cool);
    for (float y : {1.3f, 3.6f}) for (float x : {-2.15f, 0.0f, 2.15f}) lamp({x, y, -4.3f}, 7.0f, 0.38f, warm);
    lamp({-1.3f, 3.2f, -5}, 5.8f, 0.4f, warm);
    lamp({-3, 1.6f, -5.6f}, 4, 0.8f, warm);
    for (float sign : {-1.0f, 1.0f}) {
        lamp({4.4f * sign, 2, -5.8f}, 4.5f, 0.7f, warm);
        lamp({2.7f * sign, 2.5f, -6.6f}, 5, 0.45f, cool);
    }
    lamp({0, 3.8f, -6.7f}, 4.6f, 0.5f, warm);
    s.world.advance_tick();
}

bool room_frame(Stage& s, RoomPixels& pixels) {
    std::string error;
    const bool ok = s.renderer->render_to_image(s.world, s.settings, pixels, error);
    if (!ok) std::printf("    room: %s\n", error.c_str());
    JAGE_CHECK(ok && pixels.size() == 4u * s.settings.width * s.settings.height);
    return ok && pixels.size() == 4u * s.settings.width * s.settings.height;
}

// Compare the step across the boundary with the slope on either side, away from the floor's joint.
int border_step(const RoomPixels& pixels, const rn::RenderSettings& s) {
    int peak = 0;
    const auto probe = [&](std::size_t p, std::size_t step) {
        for (std::size_t i = p; i < p + 3; ++i) {
            const int across = pixels[i] - pixels[i - step];
            const int before = pixels[i - 2 * step] - pixels[i - 3 * step];
            const int after = pixels[i + 2 * step] - pixels[i + step];
            peak = std::max(peak, std::abs(2 * across - before - after));
        }
    };
    for (std::uint32_t y = 40; y < s.height - 8; ++y) {
        if (y > 460 && y < 500) continue;
        for (std::uint32_t x = 8; x < s.width - 8; ++x) {
            const std::size_t p = 4u * (y * s.width + x);
            if (x % (s.width / s.cluster_x) == 0) probe(p, 4);
            if (y % (s.height / s.cluster_y) == 0) probe(p, 4u * s.width);
        }
    }
    return peak;
}
}  // namespace

JAGE_TEST(lights, fourteen_lamps_meet_across_the_low_cluster_borders) {
    auto* device = any_native();
    if (!jage::test::require_graphics_device(device, "the lamp room")) return;
    Stage s(*device);
    crowded_room(s);
    RoomPixels pixels;
    if (!room_frame(s, pixels)) return;
    std::vector<std::uint32_t> rows;
    JAGE_CHECK(s.renderer->read_clusters(rows));
    std::uint32_t longest = 0;
    std::size_t folded = 0;
    for (std::size_t i = 0; i < rows.size(); i += rn::kClusterStride) {
        longest = std::max(longest, rows[i] & 0xFFFFu);
        if ((rows[i] & rn::kClusterFoldBit) != 0u) ++folded;
    }
    const int step = border_step(pixels, s.settings);
    std::printf("    Low: %u lamps, longest list %u, %zu folds, worst border excess %.1f sRGB levels\n", s.renderer->stats().lights, longest, folded, 0.5 * step);
    JAGE_CHECK(s.renderer->stats().lights == 14 && s.settings.max_lights_per_cluster == 8 && longest == 8 && folded > 0);
    JAGE_CHECK(step <= 8);
}

JAGE_TEST(lights, a_carried_lamp_trades_the_last_slot_without_a_flash) {
    auto* device = any_native();
    if (!jage::test::require_graphics_device(device, "the moving lamp")) return;
    Stage s(*device);
    crowded_room(s);
    RoomPixels previous;
    std::size_t last = 0;
    int peak = 0;
    for (float offset : {-0.001f, 0.001f, -0.001f}) {
        s.world.get<jage::scene::Transform>(s.room.lamp)->position.z = -crossing_depth() - offset;
        s.world.advance_tick();
        RoomPixels pixels;
        if (!room_frame(s, pixels)) return;
        std::vector<std::uint32_t> rows;
        JAGE_CHECK(s.renderer->read_clusters(rows));
        const auto& lights = s.renderer->lights();
        std::size_t listed = 0;
        for (std::size_t i = 0; i < rows.size(); i += rn::kClusterStride) {
            for (std::uint32_t j = 0; j < (rows[i] & 0xFFFFu); ++j) {
                const auto k = rows[i + 1 + j];
                if (k < lights.size() && lights[k].entity == s.room.lamp.id()) ++listed;
            }
        }
        if (!previous.empty()) {
            JAGE_CHECK(offset > 0 ? listed < last : listed > last);
            for (std::size_t i = 0; i < pixels.size(); ++i) peak = std::max(peak, std::abs(pixels[i] - previous[i]));
        }
        std::printf("    carried %+g m: in %zu lists, peak change %d sRGB levels\n", static_cast<double>(offset), listed, peak);
        last = listed;
        previous = std::move(pixels);
    }
    JAGE_CHECK(peak <= 3);
}

JAGE_TEST(lights, separate_groups_of_lamps_keep_every_byte_at_low) {
    auto* device = any_native();
    if (!jage::test::require_graphics_device(device, "two groups of lamps")) return;
    Stage s(*device);
    crowded_room(s, true);
    RoomPixels capped, full;
    if (!room_frame(s, capped)) return;
    JAGE_CHECK(s.renderer->stats().lights == 14 && s.renderer->stats().cluster_fold);
    s.settings.max_lights_per_cluster = 64;
    if (!room_frame(s, full)) return;
    std::size_t lit = 0;
    for (std::size_t i = 0; i < full.size(); i += 4) if (full[i] > 16) ++lit;
    std::printf("    separate groups: %zu lit pixels, %zu bytes, equal %d\n", lit, full.size(), capped == full ? 1 : 0);
    JAGE_CHECK(lit > 0 && capped == full && !s.renderer->stats().cluster_fold);
}
