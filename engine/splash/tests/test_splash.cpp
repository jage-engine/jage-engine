// Splash timing, geometry, colours, presenter, boot and CLI.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "jage/assets/image.hpp"
#include "jage/core/exceptions.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/project.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/splash/boot.hpp"
#include "jage/splash/presenter.hpp"
#include "jage/splash/splash.hpp"
#include "jage/splash/stage_requests.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace sp = jage::splash;
namespace js = jage::core::json;

namespace {
template <typename A, typename B> bool near(A a, B b, double eps) { return std::fabs(static_cast<double>(a) - static_cast<double>(b)) <= eps; }
sp::SplashSettings logos_settings(std::initializer_list<float> durations, sp::SplashDrawMode mode = sp::SplashDrawMode::EngineLogoBelow) {
    sp::SplashSettings s;
    s.draw_mode = mode;
    int i = 0;
    for (const float d : durations) s.logos.push_back(sp::SplashLogo{jage::schema::intern("logo" + std::to_string(i++) + ".png"), d, false});
    return s;
}
sp::ImageSizes sizes_of(std::initializer_list<std::array<std::uint32_t, 2>> logos) { sp::ImageSizes s; s.logos = logos; s.engine = {256, 256}; return s; }
int max_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return 256;
    int d = 0;
    for (std::size_t i = 0; i < a.size(); ++i) d = std::max(d, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    return d;
}
std::array<int, 3> pixel(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t x, std::uint32_t y) { const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4; return {px[i], px[i + 1], px[i + 2]}; }
}  // namespace

// The game was ready before the logos ran out: what showed then stands, and the final fade takes it from there without a jump.
JAGE_TEST(timeline, logos_ended_early_stand_as_they_were_until_the_final_fade) {
    const sp::SplashSettings s = logos_settings({2, 3});
    const sp::ImageSizes sizes = sizes_of({{512, 256}, {256, 256}});
    const sp::Timeline whole = sp::build_timeline(s);
    for (const double at : {0.3, 1.7, 2.4}) {  // the first fades in, it fades out, the last one fades in
        sp::Timeline tl = whole;
        sp::end_logos(tl, at);
        JAGE_CHECK(sp::logos_end(tl) == at && tl.total == whole.total);
        sp::end_logos(tl, at + 1);
        JAGE_CHECK(sp::logos_end(tl) == at);  // once
        const sp::FrameParams was = sp::evaluate(whole, s, sizes, at, -1, 640, 360);
        for (const double t : {at, at + 0.2, at + 3.0}) {
            const sp::FrameParams f = sp::evaluate(tl, s, sizes, t, at + 0.1, 640, 360);
            JAGE_CHECK(f.logo.visible == was.logo.visible && f.logo.logo == was.logo.logo && near(f.logo.alpha, was.logo.alpha, 1e-12));
            JAGE_CHECK(near(f.logo.rect.width(), was.logo.rect.width(), 1e-9) && near(f.engine.alpha, was.engine.alpha, 1e-12));
            JAGE_CHECK(near(f.fade_start, at + 0.1, 1e-12));
            JAGE_CHECK(f.background_scale == was.background_scale && f.background_time == at);
        }
        JAGE_CHECK(sp::evaluate(tl, s, sizes, at, -1, 640, 360).background_scale == was.background_scale);
        JAGE_CHECK(sp::evaluate(tl, s, sizes, at + 0.7, at + 0.1, 640, 360).phase == sp::Phase::Done);
    }
    sp::Timeline over = whole;
    sp::end_logos(over, whole.total + 1);
    JAGE_CHECK(sp::logos_end(over) == whole.total);
}

JAGE_TEST(timeline, fades_entries_and_the_final_fade) {
    // At a quarter of the time the triangle under the speed curve has one eighth of the area.
    JAGE_CHECK(sp::kLogoFadeSeconds == 0.5 && sp::kFinalFadeSeconds == 0.5);
    JAGE_CHECK(sp::logo_alpha(0.125, 2) == 0.125 && sp::logo_alpha(0.375, 2) == 0.875);
    JAGE_CHECK(sp::logo_alpha(1.875, 2) == 0.125 && sp::logo_alpha(2.625, 3) == 0.875);
    JAGE_CHECK(sp::logo_alpha(0.5, 2) == 1 && sp::logo_alpha(1.5, 2) == 1);
    JAGE_CHECK(sp::logo_alpha(0, 2) == 0 && sp::logo_alpha(2, 2) == 0 && sp::logo_alpha(-1, 2) == 0);
    JAGE_CHECK(sp::final_fade_weight(0) == 0 && sp::final_fade_weight(1) == 1 && sp::final_fade_weight(2) == 1);
    JAGE_CHECK(sp::final_fade_weight(0.25) == 0.125 && sp::final_fade_weight(0.5) == 0.5 && sp::final_fade_weight(0.75) == 0.875);

    // Below: logos back to back, engine logo under the whole D
    sp::SplashSettings s = logos_settings({2, 3});
    sp::Timeline tl = sp::build_timeline(s);
    JAGE_CHECK(tl.engine_below && tl.entries.size() == 2 && near(tl.total, 5, 1e-12) && near(tl.entries[1].start, 2, 1e-12));
    // durations clamp to 2..10; an entry without an image is a pause
    s = logos_settings({1, 12});
    s.logos.push_back(sp::SplashLogo{});
    tl = sp::build_timeline(s);
    JAGE_CHECK(near(tl.total, 14, 1e-12) && tl.entries[2].kind == sp::EntryKind::Pause);
    // AllSequential: the engine logo is a list entry, put first when the list has none
    s = logos_settings({2, 2}, sp::SplashDrawMode::AllSequential);
    tl = sp::build_timeline(s);
    JAGE_CHECK(!tl.engine_below && tl.entries.size() == 3 && tl.entries[0].kind == sp::EntryKind::Engine && near(tl.total, 6, 1e-12));
    s.logos.insert(s.logos.begin() + 1, sp::SplashLogo{jage::schema::StringId{}, 3, true});
    tl = sp::build_timeline(s);
    JAGE_CHECK(tl.entries.size() == 3 && tl.entries[1].kind == sp::EntryKind::Engine && near(tl.entries[1].duration, 3, 1e-12) && near(tl.total, 7, 1e-12));
    s.show_engine_logo = false;
    tl = sp::build_timeline(s);
    JAGE_CHECK(tl.entries.size() == 2 && !tl.engine_below);
    // Below with an empty list: the engine logo alone for 2 s; nothing at all without the engine logo
    s = sp::SplashSettings{};
    tl = sp::build_timeline(s);
    JAGE_CHECK(tl.entries.size() == 1 && tl.entries[0].kind == sp::EntryKind::Engine && near(tl.total, 2, 1e-12));
    s.show_engine_logo = false;
    JAGE_CHECK(sp::build_timeline(s).total == 0);
    // minimum_seconds moves D with the last entry held at its own duration (no slower zoom), or adds a pause to an empty list
    s.minimum_seconds = 3.0f;
    tl = sp::build_timeline(s);
    JAGE_CHECK(tl.entries.size() == 1 && tl.entries[0].kind == sp::EntryKind::Pause && near(tl.total, 3, 1e-12));
    s.show_engine_logo = true;
    s.minimum_seconds = 5.0f;
    tl = sp::build_timeline(s);
    JAGE_CHECK(tl.entries.size() == 1 && tl.entries[0].kind == sp::EntryKind::Engine && near(tl.entries[0].duration, 2, 1e-12) && near(tl.total, 5, 1e-12));
    const sp::FrameParams held_min = sp::evaluate(tl, s, sizes_of({}), 4.0, -1, 1280, 720);
    JAGE_CHECK(held_min.phase == sp::Phase::Logos && held_min.engine.visible && held_min.engine.alpha == 1);
    s = logos_settings({2, 3});
    s.minimum_seconds = 4.0f;
    JAGE_CHECK(near(sp::build_timeline(s).total, 5, 1e-12));
    // a missing image turns into a pause
    s = logos_settings({2, 2});
    const std::vector<bool> present = {true, false};
    tl = sp::build_timeline(s, &present);
    JAGE_CHECK(tl.entries[1].kind == sp::EntryKind::Pause);

    // phases: the scene was ready early -> the fade starts at D; slow scene -> hold, frozen background zoom
    s = logos_settings({2, 2});
    tl = sp::build_timeline(s);
    const sp::ImageSizes sz = sizes_of({{512, 256}, {256, 256}});
    sp::FrameParams f = sp::evaluate(tl, s, sz, 1.0, 0.5, 1280, 720);
    JAGE_CHECK(f.phase == sp::Phase::Logos && f.logo.visible && f.logo.logo == 0 && f.engine.visible && near(f.fade_start, 4, 1e-12));
    f = sp::evaluate(tl, s, sz, 0.125, -1, 1280, 720);
    JAGE_CHECK(f.engine.alpha == 0.125 && f.logo.alpha == 0.125);
    f = sp::evaluate(tl, s, sz, 2.125, -1, 1280, 720);
    JAGE_CHECK(f.engine.alpha == 1 && f.logo.alpha == 0.125);
    // one phase: the last logo and the engine logo never fade out by themselves, the final fade takes them into the scene
    f = sp::evaluate(tl, s, sz, 3.9, 0.5, 1280, 720);
    JAGE_CHECK(f.logo.visible && f.logo.logo == 1 && f.logo.alpha == 1 && f.engine.alpha == 1);
    f = sp::evaluate(tl, s, sz, 4.25, 0.5, 1280, 720);
    JAGE_CHECK(f.phase == sp::Phase::Fading && near(f.scene_weight, 0.5, 1e-12) && f.logo.visible && f.logo.alpha == 1 && f.engine.visible && f.engine.alpha == 1);
    JAGE_CHECK(f.background_time == 4);
    f = sp::evaluate(tl, s, sz, 4.5, 0.5, 1280, 720);
    JAGE_CHECK(f.phase == sp::Phase::Done && f.scene_weight == 1);
    // a 12 s load: the last logo and the engine logo hold still at their end state, the background zoom frozen at its D value
    const sp::FrameParams h1 = sp::evaluate(tl, s, sz, 6.0, -1, 1280, 720), h2 = sp::evaluate(tl, s, sz, 11.0, -1, 1280, 720);
    JAGE_CHECK(h1.phase == sp::Phase::Holding && h2.phase == sp::Phase::Holding && h1.background_scale == h2.background_scale && near(h1.background_time, 4, 1e-12));
    JAGE_CHECK(h1.background_scale == 33.0 / 32 && h1.logo.visible && h1.logo.logo == 1 && h1.logo.alpha == 1 && h1.engine.visible && h1.engine.alpha == 1);
    const sp::Rect fitted = sp::fit_rect(sp::logo_box(1280, 720, true), 256, 256);
    JAGE_CHECK(h1.logo.rect.x0 == fitted.x0 && h1.logo.rect.y1 == fitted.y1 && h2.logo.rect.x0 == fitted.x0);
    f = sp::evaluate(tl, s, sz, 12.25, 12.0, 1280, 720);
    JAGE_CHECK(f.phase == sp::Phase::Fading && near(f.fade_start, 12, 1e-12) && near(f.scene_weight, 0.5, 1e-12) && f.background_time == 4);
    // show_splash off: no timeline, the background until the scene, then the 0.5 s fade
    s.show_splash = false;
    tl = sp::build_timeline(s);
    f = sp::evaluate(tl, s, sz, 0.1, -1, 1280, 720);
    JAGE_CHECK(!tl.shown && f.phase == sp::Phase::Holding && !f.logo.visible && !f.engine.visible);
}

JAGE_TEST(timeline, the_strip_of_the_engine_logo_jumps_at_its_times_and_the_logo_rests_between) {
    const auto step = [](double begin, int n) { return begin + sp::kStripStepSeconds * (n + 0.5); };
    const double places[14] = {104, 104, -120, 230, 104, 104, 104, -190, 60, 260, 104, 104, 104, -70};
    for (const double begin : {0.7, 6.7, 12.7})
        for (int n = 0; n < 14; ++n) JAGE_CHECK(sp::strip_place(step(begin, n)) == places[n]);
    for (const double rest : {-1.0, 0.0, 0.69, 1.69, 2.0, 6.69, 7.69, 12.69}) JAGE_CHECK(sp::strip_place(rest) == 0);
    JAGE_CHECK(0.7 + 14 * sp::kStripStepSeconds < sp::kMinLogoSeconds);  // the first movement ends while the shortest logo stands
    // the final fade lets a movement go on and begins none
    JAGE_CHECK(sp::strip_place(step(6.7, 3), 6.75) == 230 && sp::strip_place(step(6.7, 3), 6.7) == 0 && sp::strip_place(step(6.7, 3), 2.0) == 0);

    // alone, under the logos of a game and as an entry of the list, whose clock starts with the entry
    const sp::ImageSizes sizes = sizes_of({{512, 256}, {256, 256}});
    const auto strip_at = [&](const sp::SplashSettings& s, double t, double ready = -1) { return sp::evaluate(sp::build_timeline(s), s, sizes, t, ready, 1280, 720).engine_strip; };
    for (sp::SplashSettings s : {sp::SplashSettings{}, logos_settings({2, 2})}) {
        JAGE_CHECK(strip_at(s, 0.6) == 0 && strip_at(s, step(0.7, 2)) == -120 && strip_at(s, 1.9) == 0 && strip_at(s, step(6.7, 9)) == 260);
        JAGE_CHECK(strip_at(s, step(6.7, 9), 6.8) == 260 && strip_at(s, step(6.7, 9), 6.5) == 0);
        s.animation = sp::SplashAnimation::Custom;
        JAGE_CHECK(strip_at(s, step(0.7, 2)) == -120);
        s.animation = sp::SplashAnimation::Static;
        JAGE_CHECK(strip_at(s, step(0.7, 2)) == 0 && strip_at(s, step(6.7, 9)) == 0);
    }
    sp::SplashSettings list = logos_settings({2, 2}, sp::SplashDrawMode::AllSequential);
    list.logos.push_back(sp::SplashLogo{jage::schema::StringId{}, 3, true});
    JAGE_CHECK(strip_at(list, step(0.7, 2)) == 0 && strip_at(list, step(4.7, 2)) == -120 && strip_at(list, step(10.7, 7)) == -190);
}

JAGE_TEST(layout, logo_boxes_share_the_short_side_grid) {
    // At 720p each cell is 45 pixels. A single logo has 12 cells on the short side and up to 24 on the long.
    const sp::Box landscape = sp::logo_box(1280, 720, false);
    const sp::Box portrait = sp::logo_box(720, 1280, false);
    JAGE_CHECK(landscape.width == 960 && landscape.height == 540 && landscape.centre_x == 640 && landscape.centre_y == 360);
    JAGE_CHECK(portrait.width == 540 && portrait.height == 960 && portrait.centre_x == 360 && portrait.centre_y == 640);
    JAGE_CHECK(sp::logo_box(2880, 720, false).width == 1080 && sp::logo_box(720, 2880, false).height == 1080);
    JAGE_CHECK(sp::fit_rect(landscape, 64, 64).width() == sp::fit_rect(landscape, 2048, 2048).width());
    const sp::Rect below = sp::fit_rect(sp::logo_box(1280, 720, true), 512, 256);
    JAGE_CHECK(below.width() == 540 && below.y0 == 45 && below.y1 == 315);
    const sp::Box slot = sp::engine_slot(1280, 720, false);
    JAGE_CHECK(slot.width == 450 && slot.height == 180 && slot.centre_x == 640 && slot.centre_y == 495);
    JAGE_CHECK(sp::engine_slot(720, 1280, false).centre_y == 775);
    JAGE_CHECK(sp::engine_slot(720, 720, false).centre_y == 495 && sp::engine_slot(720, 721, false).centre_y == 495.5);
    JAGE_CHECK(sp::engine_slot_pixels(1080) == 675 && sp::engine_slot_pixels(721) == 451);
    const sp::Rect alone = sp::fit_rect(sp::engine_slot(1280, 720, true), 1024, 1024);
    JAGE_CHECK(alone.width() == 180 && (alone.y0 + alone.y1) / 2 == 360);
    sp::SplashSettings big = logos_settings({2, 2});
    JAGE_CHECK(big.engine_logo_height == 0.25f && sp::engine_logo_pixels(big, 720) == 180 && sp::engine_logo_pixels(big, 1440) == 360);
    big.engine_logo_height = 0.2f;
    JAGE_CHECK(sp::engine_logo_pixels(big, 720) == 144 && sp::engine_logo_pixels(big, 1440) == 288);
    // a window without a size yet (Android before its surface) gets the largest drawing, which any later size scales down
    std::uint32_t largest = 0;
    for (const jage::platform::SplashLogoImage& i : jage::platform::splash_logo_images(false)) largest = std::max(largest, i.height);
    jage::assets::Image unsized, smallest, at_1080, light;
    std::string logo_error;
    JAGE_CHECK(sp::engine_logo_image(false, 0, 0, unsized, logo_error) && unsized.height == largest && largest == 512);
    JAGE_CHECK(sp::engine_logo_image(false, 1, 1, smallest, logo_error) && smallest.height == 64);
    // A 675 by 270 slot fits either drawing at 256 pixels high.
    const sp::SplashSettings defaults;
    JAGE_CHECK(sp::engine_logo_for(defaults, 1080, at_1080, logo_error) && at_1080.height == 256 && at_1080.width > 3 * at_1080.height);
    // the light style takes JAGE's logo for light surfaces, a drawing of its own
    sp::SplashSettings light_style;
    light_style.style = sp::SplashStyle::DarkOnLight;
    JAGE_CHECK(sp::engine_logo_for(light_style, 1080, light, logo_error) && light.height == 256 && light.width != at_1080.width);
    big.engine_logo_height = 0.3f;
    const sp::FrameParams fb = sp::evaluate(sp::build_timeline(big), big, sizes_of({{512, 256}, {256, 256}}), 1.0, -1, 1280, 720);
    JAGE_CHECK(near(fb.engine.rect.height(), 216, 1e-4) && near((fb.engine.rect.y0 + fb.engine.rect.y1) / 2, 495, 1e-9) && sp::engine_logo_pixels(big, 720) == 216);
    std::string slot_error;
    js::Value slot_json(js::Object{});
    JAGE_CHECK(sp::set_field(slot_json, "engine_logo_height", js::Value(0.25), slot_error) && !sp::set_field(slot_json, "engine_logo_height", js::Value(0.6), slot_error));
    // layout at the default and at the 0.4 maximum: the slot stays on screen and below the Below logo box (no overlap) at common sizes
    for (const double slot_height : {sp::kEngineSlotHeight, 0.4}) {
        for (const auto wh : {std::pair{1280.0, 720.0}, std::pair{1920.0, 1080.0}, std::pair{1080.0, 1920.0}, std::pair{2048.0, 2048.0}, std::pair{720.0, 1280.0}, std::pair{1600.0, 720.0}}) {
            const sp::Box eb = sp::engine_slot(wh.first, wh.second, false, slot_height);
            const sp::Box lb = sp::logo_box(wh.first, wh.second, true);
            JAGE_CHECK(eb.centre_y - eb.height / 2 >= lb.centre_y + lb.height / 2);
            JAGE_CHECK(eb.centre_y + eb.height / 2 <= wh.second);
        }
    }
    // the frame evaluation uses these: the engine logo in its Below slot during logo 1
    const sp::SplashSettings s = logos_settings({2, 2});
    const sp::FrameParams f = sp::evaluate(sp::build_timeline(s), s, sizes_of({{512, 256}, {256, 256}}), 1.0, -1, 1280, 720);
    JAGE_CHECK(near(f.engine.rect.height(), 180, 1e-9) && near((f.engine.rect.y0 + f.engine.rect.y1) / 2, 495, 1e-9) && near(f.engine.alpha, 1, 1e-12));
    JAGE_CHECK(near(f.logo.rect.height(), 270 * (31.0 / 32), 1e-9) && near((f.logo.rect.y0 + f.logo.rect.y1) / 2, 180, 1e-9));
}

JAGE_TEST(zoom, travel_is_bounded_per_entry_and_per_sequence) {
    sp::SplashSettings s;
    s.animation = sp::SplashAnimation::Static;
    JAGE_CHECK(sp::logo_zoom_rate(s) == 0 && sp::background_zoom_rate(s) == 0);
    s.animation = sp::SplashAnimation::Dolly;
    const double logo = sp::logo_zoom_rate(s), background = sp::background_zoom_rate(s);
    JAGE_CHECK(logo == 1.0 / 16 && background == 1.0 / 32);
    JAGE_CHECK(sp::logo_scale(0, 2, logo) == 15.0 / 16 && sp::logo_scale(2, 2, logo) == 1);
    JAGE_CHECK(sp::logo_scale(0.5, 2, logo) == 121.0 / 128 && sp::logo_scale(2.5, 10, logo) == 121.0 / 128);
    JAGE_CHECK(sp::background_scale(0, 4, background) == 1 && sp::background_scale(1, 4, background) == 257.0 / 256);
    JAGE_CHECK(sp::background_scale(4, 4, background) == 33.0 / 32 && sp::background_scale(150, 100, background) == 33.0 / 32);
    JAGE_CHECK(sp::background_scale(1, 0, background) == 1 && sp::logo_scale(0, 0, logo) == 1);
    s.animation = sp::SplashAnimation::Custom;
    s.logo_zoom = 0.5f;
    s.background_zoom = 0.25f;
    JAGE_CHECK(sp::logo_zoom_rate(s) == logo && sp::background_zoom_rate(s) == background);
    s.logo_zoom = s.background_zoom = 1.0f;
    JAGE_CHECK(sp::logo_scale(0, 10, sp::logo_zoom_rate(s)) == 7.0 / 8);
    JAGE_CHECK(sp::background_scale(60, 60, sp::background_zoom_rate(s)) == 9.0 / 8);
}

JAGE_TEST(overlay, both_styles_leave_the_same_fraction_of_excess) {
    using C = std::array<std::uint8_t, 3>;
    const auto dark = sp::SplashStyle::LightOnDark, light = sp::SplashStyle::DarkOnLight;
    const C base{255, 160, 80};
    JAGE_CHECK(sp::apply_overlay8(dark, 0, base) == base);
    JAGE_CHECK((sp::apply_overlay8(dark, 1, base) == C{128, 80, 40}));
    JAGE_CHECK((sp::apply_overlay8(dark, 0.5, base) == C{159, 100, 50}));
    JAGE_CHECK((sp::apply_overlay8(light, 0.5, C{0, 95, 175}) == C{96, 155, 205}));
    JAGE_CHECK(sp::apply_overlay8(dark, 1, sp::kLightOnDarkBackground) == sp::kLightOnDarkBackground);
    JAGE_CHECK(sp::apply_overlay8(light, 1, sp::kDarkOnLightBackground) == sp::kDarkOnLightBackground);
    double c[] = {0.25, 0.5, 0.75};
    sp::apply_overlay(dark, 0.25, c);
    const double furthest = 0.5 + 0.25 * (0.75 * 0.75);
    JAGE_CHECK(near(c[2], furthest, 1e-12) && near(3 * c[0], furthest, 1e-12) && near(3 * c[1], 2 * furthest, 1e-12));
}

// ---- background: cover scale, portrait image, Gaussian blur sigma ---------------------------------------
JAGE_TEST(background, cover_portrait_and_blur) {
    JAGE_CHECK(near(sp::cover_scale(1280, 720, 1024, 512), 1.40625, 1e-12));   // max(W / 1024, H / 512)
    JAGE_CHECK(near(sp::cover_scale(1920, 1080, 1024, 512), 2.109375, 1e-12));
    JAGE_CHECK(near(sp::cover_scale(720, 1280, 1024, 512), 2.5, 1e-12));
    JAGE_CHECK(near(sp::cover_scale(1280, 720, 512, 1024), 2.5, 1e-12));        // derived: any source size covers
    double sx = 0, sy = 0;
    sp::blur_sigma(1024, 512, sx, sy);
    JAGE_CHECK(sx == 4 && sy == 4 && sx * sp::cover_scale(1280, 720, 1024, 512) == 720.0 / 128);
    sp::blur_sigma(1024, 2048, sx, sy);
    JAGE_CHECK(sx == 8 && sy == 8);
    sp::blur_sigma(8192, 8192, sx, sy);
    JAGE_CHECK(3 * sx == 127 && sx == sy);
    // the separable blur on a vertical step: the 16 to 84 percent rise spans 2 sigma
    jage::assets::Image step;
    step.width = 256;
    step.height = 8;
    step.pixels.resize(256 * 8 * 4);
    for (std::uint32_t y = 0; y < 8; ++y) for (std::uint32_t x = 0; x < 256; ++x) for (int c = 0; c < 4; ++c) step.pixels[(y * 256 + x) * 4 + static_cast<std::size_t>(c)] = c == 3 ? 255 : (x >= 128 ? 255 : 0);
    const jage::assets::Image b = sp::blur_image(step, 8.0, 0.0);
    double x16 = 0, x84 = 0;
    for (std::uint32_t x = 1; x < 256; ++x) {
        const double v0 = b.pixels[(4 * 256 + x - 1) * 4] / 255.0, v1 = b.pixels[(4 * 256 + x) * 4] / 255.0;
        if (v0 < 0.1587 && v1 >= 0.1587) x16 = x - 1 + (0.1587 - v0) / (v1 - v0);
        if (v0 < 0.8413 && v1 >= 0.8413) x84 = x - 1 + (0.8413 - v0) / (v1 - v0);
    }
    JAGE_CHECK(near(x84 - x16, 16.0, 0.6));
    // portrait: the portrait image when the screen is taller than wide
    JAGE_CHECK(sp::evaluate(sp::build_timeline(sp::SplashSettings{}), sp::SplashSettings{}, sp::ImageSizes{}, 0, -1, 720, 1280).portrait);
    JAGE_CHECK(!sp::evaluate(sp::build_timeline(sp::SplashSettings{}), sp::SplashSettings{}, sp::ImageSizes{}, 0, -1, 1280, 1280).portrait);
}

// ---- settings: schema, project.json, profiles, editor edits -----------------------------------------------
JAGE_TEST(settings, json_round_trip_profiles_and_field_edits) {
    sp::SplashSettings s = logos_settings({2.5f, 4});
    s.style = sp::SplashStyle::DarkOnLight;
    s.animation = sp::SplashAnimation::Custom;
    s.logo_zoom = 0.25f;
    s.background_image = jage::schema::intern("assets/bg.png");
    const js::Value v = sp::settings_to_json(s);
    JAGE_CHECK(v.find("style")->as_string() == "DarkOnLight" && v.find("animation")->as_string() == "Custom" && v.find("logos")->as_array().size() == 2);
    sp::SplashSettings back;
    std::vector<std::string> issues;
    JAGE_CHECK(sp::settings_from_json(v, back, issues) && issues.empty());
    JAGE_CHECK(js::write(sp::settings_to_json(back)) == js::write(v));
    // Default fills are the plates of the two embedded drawings.
    sp::SplashSettings d;
    JAGE_CHECK(sp::settings_from_json(js::Value(js::Object{}), d, issues) && d.style == sp::SplashStyle::LightOnDark && d.animation == sp::SplashAnimation::Dolly && d.show_engine_logo && d.blur_background && d.overlay_opacity == 1);
    JAGE_CHECK(near(d.background_color.r * 255, 5, 1e-3) && near(d.background_color.g * 255, 7, 1e-3) && near(d.background_color.b * 255, 10, 1e-3));
    const js::Value light(js::Object{{"style", js::Value("DarkOnLight")}});
    JAGE_CHECK(sp::settings_from_json(light, d, issues) && near(d.background_color.r * 255, 242, 1e-3) && near(d.background_color.g * 255, 245, 1e-3) && near(d.background_color.b * 255, 247, 1e-3));
    // ranges: a 12 s logo or an overlay of 2 is rejected; an unknown enum name too
    js::Value bad = v;
    std::string error;
    JAGE_CHECK(!sp::set_field(bad, "logos.0.duration", js::Value(12.0), error));
    JAGE_CHECK(!sp::set_field(bad, "overlay_opacity", js::Value(2.0), error));
    JAGE_CHECK(!sp::set_field(bad, "style", js::Value("Purple"), error));
    JAGE_CHECK(!sp::set_field(bad, "no_such_field", js::Value(1), error));
    // edits by dotted path, the inspector's "+" (null entry becomes a default logo)
    js::Value edit(js::Object{});
    JAGE_CHECK(sp::set_field(edit, "logos", js::Value(js::Array{js::Value(), js::Value()}), error));
    JAGE_CHECK(sp::set_field(edit, "logos.1.duration", js::Value(5.0), error));
    JAGE_CHECK(sp::settings_from_json(edit, back, issues) && back.logos.size() == 2 && back.logos[1].duration == 5.0f && back.logos[0].duration == 2.0f);
    // a style switch carries the untouched default colour over
    JAGE_CHECK(sp::set_field(edit, "style", js::Value("DarkOnLight"), error));
    JAGE_CHECK(sp::settings_from_json(edit, back, issues) && near(back.background_color.r * 255, 242, 1e-3));
    JAGE_CHECK(sp::set_field(edit, "background_color", js::Value(js::Array{js::Value(1.0), js::Value(0.0), js::Value(0.0), js::Value(1.0)}), error));
    JAGE_CHECK(sp::set_field(edit, "style", js::Value("LightOnDark"), error));
    JAGE_CHECK(sp::settings_from_json(edit, back, issues) && back.background_color.r == 1.0f);  // a chosen colour stays
    // the profile's keys over the project's
    js::Object project, profile, splash_base, splash_switch;
    splash_base.emplace_back("overlay_opacity", js::Value(0.5));
    splash_base.emplace_back("blur_background", js::Value(true));
    splash_switch.emplace_back("blur_background", js::Value(false));
    project.emplace_back("splash", js::Value(std::move(splash_base)));
    profile.emplace_back("splash", js::Value(std::move(splash_switch)));
    const js::Value profile_value(std::move(profile));
    const js::Value merged = sp::project_splash_json(js::Value(std::move(project)), &profile_value);
    JAGE_CHECK(merged.find("overlay_opacity")->as_double() == 0.5 && !merged.find("blur_background")->as_bool());

    // Splash colours require 4 finite floats in 0..1; wrong lengths and out-of-range values fail naming the field
    {
        js::Value bad_len, bad_range, bad_neg, ok_bounds;
        js::ParseError pe;
        JAGE_CHECK(js::parse(R"({"background_color":[26,36,60],"progress_color":[242,179,61,255]})", bad_len, pe));
        sp::SplashSettings parsed;
        std::vector<std::string> col_issues;
        const bool ok_bad = sp::settings_from_json(bad_len, parsed, col_issues);
        JAGE_CHECK(!ok_bad);
        bool named_bg = false, named_prog = false;
        for (const std::string& msg : col_issues) {
            if (msg.find("background_color") != std::string::npos && msg.find("0..1") != std::string::npos) named_bg = true;
            if (msg.find("progress_color") != std::string::npos && msg.find("0..1") != std::string::npos) named_prog = true;
        }
        std::printf("    bad splash colours: ok=%d issues=%zu named_bg=%d named_prog=%d prog_r=%.1f\n",
                    ok_bad ? 1 : 0, col_issues.size(), named_bg ? 1 : 0, named_prog ? 1 : 0, static_cast<double>(parsed.progress_color.r));
        JAGE_CHECK(named_bg && named_prog);
        JAGE_CHECK(parsed.progress_color.r >= 0.0f && parsed.progress_color.r <= 1.0f);

        js::Value edit_len(js::Object{});
        JAGE_CHECK(!sp::set_field(edit_len, "background_color", js::Value(js::Array{js::Value(26), js::Value(36), js::Value(60)}), error));
        JAGE_CHECK(error.find("background_color") != std::string::npos && error.find("0..1") != std::string::npos && edit_len.find("background_color") == nullptr);
        js::Value edit_range(js::Object{});
        JAGE_CHECK(!sp::set_field(edit_range, "progress_color", js::Value(js::Array{js::Value(242), js::Value(179), js::Value(61), js::Value(255)}), error));
        JAGE_CHECK(error.find("progress_color") != std::string::npos && error.find("0..1") != std::string::npos && edit_range.find("progress_color") == nullptr);

        JAGE_CHECK(js::parse(R"({"background_color":[-0.1,0,0,1]})", bad_neg, pe));
        col_issues.clear();
        JAGE_CHECK(!sp::settings_from_json(bad_neg, parsed, col_issues) && !col_issues.empty());

        JAGE_CHECK(js::parse(R"({"background_color":[0,0.5,1,1],"progress_color":[1,0.7,0.2,1]})", ok_bounds, pe));
        col_issues.clear();
        JAGE_CHECK(sp::settings_from_json(ok_bounds, parsed, col_issues) && col_issues.empty());
        JAGE_CHECK(near(parsed.background_color.g, 0.5, 1e-6) && near(parsed.progress_color.r, 1.0, 1e-6));
    }
}

// ---- reference compositor ---------------------------------------------------------------------------------
JAGE_TEST(reference, logo_background_and_scene_pixels) {
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    JAGE_CHECK(images.engine.height == 256 && images.engine.width > 3 * images.engine.height);  // JAGE's wordmark
    const std::vector<bool> present = images.present();
    const sp::Timeline tl = sp::build_timeline(s, &present);
    sp::ReferenceCompositor ref(s, images);
    // logo A at full opacity in the box centre: magenta over everything
    sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), 1.0, -1, 320, 180);
    std::vector<std::uint8_t> px, again;
    ref.render(f, px);
    ref.render(f, again);
    JAGE_CHECK(px == again);
    const auto centre = pixel(px, 320, 160, 45);
    JAGE_CHECK(centre[0] == 255 && centre[1] == 0 && centre[2] == 255);
    f = sp::evaluate(tl, s, images.sizes(), 0.25, -1, 320, 180);
    ref.render(f, px);
    JAGE_CHECK(near(pixel(px, 320, 160, 45)[0], 207, 1));
    const jage::assets::Image& blurred = ref.blurred(false);
    JAGE_CHECK(blurred.width == 1024);
    // the background alone, overlay 0.5 LightOnDark: a pause frame equals the image after the overlay
    f = sp::evaluate(tl, s, images.sizes(), 5.0, -1, 320, 180);
    JAGE_CHECK(!f.logo.visible && f.engine.visible);
    ref.render(f, px);
    JAGE_CHECK(pixel(px, 320, 160, 45)[0] == 159);
    // show_splash off: the background colour after the overlay, everywhere
    sp::SplashSettings off = s;
    off.show_splash = false;
    sp::ReferenceCompositor ref_off(off, images);
    const sp::FrameParams fo = sp::evaluate(sp::build_timeline(off), off, images.sizes(), 0.0, -1, 64, 36);
    ref_off.render(fo, px);
    const auto bg = sp::apply_overlay8(off.style, static_cast<double>(off.overlay_opacity), {0, 0, 255});
    JAGE_CHECK(pixel(px, 64, 0, 0)[2] == bg[2] && pixel(px, 64, 63, 35)[2] == bg[2]);
    // the final fade on 8-bit display values: half way, (q + scene) / 2
    std::vector<std::uint8_t> scene(64 * 36 * 4, 0);
    for (std::size_t i = 0; i < scene.size(); i += 4) { scene[i] = 200; scene[i + 3] = 255; }
    sp::FrameParams half = fo;
    half.scene_weight = 0.5;
    ref_off.render(half, px, &scene);
    JAGE_CHECK(pixel(px, 64, 10, 10)[0] == 100 && near(pixel(px, 64, 10, 10)[2], bg[2] / 2.0, 0.51));
}

// Bug: straight-alpha sampling blended the black of transparent texels into a logo's edge, a grey rim on a light splash.
JAGE_TEST(reference, a_logo_edge_on_a_light_background_is_never_darker_than_logo_and_background) {
    sp::SplashSettings s = logos_settings({2});
    s.style = sp::SplashStyle::DarkOnLight;
    s.background_color = jage::schema::Color{0.875f, 0.875f, 0.875f, 1.0f};
    s.overlay_opacity = 0.0f;
    s.show_engine_logo = false;
    s.animation = sp::SplashAnimation::Static;
    sp::SplashImages images;
    jage::assets::Image block;
    block.width = block.height = 64;
    block.pixels.assign(64 * 64 * 4, 0);  // transparent black
    for (std::uint32_t y = 16; y < 48; ++y)
        for (std::uint32_t x = 16; x < 48; ++x)
            for (std::size_t c = 0; c < 4; ++c) block.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4 + c] = 255;
    images.logos = {block};
    const std::vector<bool> present = images.present();
    const sp::Timeline tl = sp::build_timeline(s, &present);
    const sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), 1.0, -1, 301, 167);  // the logo box scales 64 px by a non-integer factor
    JAGE_CHECK(f.logo.visible && f.logo.alpha == 1);
    sp::ReferenceCompositor ref(s, images);
    std::vector<std::uint8_t> cpu;
    ref.render(f, cpu);
    int darkest = 255;
    for (std::size_t i = 0; i < cpu.size(); i += 4) darkest = std::min({darkest, static_cast<int>(cpu[i]), static_cast<int>(cpu[i + 1]), static_cast<int>(cpu[i + 2])});
    JAGE_CHECK(darkest >= 223);
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::Presenter presenter(*dev);
    std::string error;
    std::vector<std::uint8_t> gpu;
    JAGE_CHECK(presenter.init(s, images, error) && presenter.render_to_image(f, gpu, error));
    JAGE_CHECK(max_diff(gpu, cpu) <= 2);
}

JAGE_TEST(reference, portrait_only_background) {
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    images.background_portrait = images.background;
    images.background = jage::assets::Image{};
    s.background_image = jage::schema::StringId{};
    s.background_portrait = jage::schema::intern("generated/portrait.png");
    s.overlay_opacity = 0.0f;
    const sp::Timeline tl = sp::build_timeline(s);
    sp::ReferenceCompositor ref(s, images);
    std::vector<std::uint8_t> land, port;
    ref.render(sp::evaluate(tl, s, images.sizes(), 5.0, -1, 64, 36), land);
    ref.render(sp::evaluate(tl, s, images.sizes(), 5.0, -1, 36, 64), port);
    JAGE_CHECK((pixel(land, 64, 1, 1) == std::array<int, 3>{0, 0, 255}));  // the background colour
    JAGE_CHECK(pixel(port, 36, 1, 1)[0] > 200);                           // the (orange and white) image
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::Presenter presenter(*dev);
    std::string error;
    JAGE_CHECK(presenter.init(s, images, error));
    for (const auto& [w, h] : {std::pair<std::uint32_t, std::uint32_t>{64, 36}, {36, 64}}) {
        const sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), 5.0, -1, w, h);
        std::vector<std::uint8_t> gpu, cpu;
        JAGE_CHECK(presenter.render_to_image(f, gpu, error));
        ref.render(f, cpu);
        JAGE_CHECK(max_diff(gpu, cpu) <= 2);
    }
}

// ---- GPU presenter (Metal, D3D12) against the reference ----------------------------------------------------
JAGE_TEST(gpu, equal_blur_across_both_edges_and_a_quarter_of_the_excess_at_half_opacity) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash blur and overlay");
    if (!dev) return;
    sp::SplashSettings s;
    s.show_engine_logo = false;
    s.animation = sp::SplashAnimation::Static;
    s.overlay_opacity = 0.5f;
    sp::SplashImages images;
    auto& bg = images.background;
    bg.width = 256;
    bg.height = 128;
    bg.pixels.assign(256 * 128 * 4, 255);
    for (std::size_t y = 0; y < 128; ++y)
        for (std::size_t x = 0; x < 256; ++x)
            if (x >= 128 || y >= 64)
                for (std::size_t c = 0; c < 3; ++c) bg.pixels[(y * 256 + x) * 4 + c] = 0;
    const auto frame = sp::evaluate(sp::build_timeline(s), s, images.sizes(), 0, -1, 256, 128);
    sp::Presenter presenter(*dev);
    std::string error;
    std::vector<std::uint8_t> gpu, cpu;
    JAGE_CHECK(presenter.init(s, images, error) && presenter.render_to_image(frame, gpu, error));
    sp::ReferenceCompositor(s, images).render(frame, cpu);
    // At the first black texel only one wing of the unit sigma kernel covers white.
    const double wing = std::exp(-0.5) + std::exp(-2.0) + std::exp(-4.5);
    const double edge = 255 * wing / (1 + 2 * wing);
    JAGE_CHECK(near(pixel(cpu, 256, 128, 32)[0], edge, 0.5) && near(pixel(cpu, 256, 64, 64)[0], edge, 0.5));
    JAGE_CHECK(pixel(cpu, 256, 64, 32)[0] == 159);
    const int diff = max_diff(gpu, cpu);
    std::printf("    blur edges %d %d, white after overlay %d, max GPU difference %d\n",
                pixel(gpu, 256, 128, 32)[0], pixel(gpu, 256, 64, 64)[0], pixel(gpu, 256, 64, 32)[0], diff);
    JAGE_CHECK(diff <= 2);
}

JAGE_TEST(gpu, presenter_matches_reference_and_is_deterministic) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    images.background_portrait = images.background;
    for (std::size_t i = 0; i < images.background_portrait.pixels.size(); i += 4) images.background_portrait.pixels[i + 1] = 40;
    s.background_portrait = jage::schema::intern("generated/portrait.png");
    s.style = sp::SplashStyle::DarkOnLight;
    sp::Presenter presenter(*dev);
    std::string error;
    JAGE_CHECK(presenter.init(s, images, error));
    sp::ReferenceCompositor ref(s, images);
    const std::vector<bool> present = images.present();
    const sp::Timeline tl = sp::build_timeline(s, &present);
    struct Shot { double t; std::uint32_t w, h; };
    for (const Shot shot : {Shot{0.4, 320, 180}, Shot{3.5, 180, 320}, Shot{6.25, 320, 180}}) {
        const sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), shot.t, 0.0, shot.w, shot.h);
        std::vector<std::uint8_t> a, b, cpu;
        std::vector<std::uint8_t> scene(static_cast<std::size_t>(shot.w) * shot.h * 4, 255);
        JAGE_CHECK(presenter.render_to_image(f, a, error, &scene));
        JAGE_CHECK(presenter.render_to_image(f, b, error, &scene));
        ref.render(f, cpu, &scene);
        JAGE_CHECK(a == b);  // byte-identical frames
        const int diff = max_diff(a, cpu);
        if (diff > 2) std::printf("splash gpu t=%.2f %ux%u: max difference %d\n", shot.t, shot.w, shot.h, diff);
        JAGE_CHECK(diff <= 2);
    }
    JAGE_CHECK(presenter.stats().blur_passes == 4);  // two per background image, once
}

// A splash without a background image makes no blur pipeline: a first start compiles only what its frames draw with.
// Review: a window that opened with no size (Android before its surface) kept the largest drawing; a resize hands the presenter the right one.
JAGE_TEST(gpu, a_new_engine_logo_replaces_the_drawing_the_presenter_opened_with) {
    sp::SplashSettings s;
    sp::SplashImages images;
    std::string error;
    JAGE_CHECK(sp::engine_logo_for(s, 0, images.engine, error, &images.strip) && images.engine.height == 512);
    const sp::Timeline tl = sp::build_timeline(s);
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::Presenter presenter(*dev);
    JAGE_CHECK(presenter.init(s, images, error));
    sp::SplashImages sized = images;
    JAGE_CHECK(sp::engine_logo_for(s, 360, sized.engine, error, &sized.strip) && sized.engine.height == 128 && sized.strip.image.height < images.strip.image.height);
    presenter.set_engine_logo(sized.engine, sized.strip);  // the frame below lies in a step of the movement
    const sp::FrameParams f = sp::evaluate(tl, s, sized.sizes(), 1.0, -1, 640, 360);
    std::vector<std::uint8_t> gpu, cpu;
    JAGE_CHECK(presenter.render_to_image(f, gpu, error));
    sp::ReferenceCompositor ref(s, sized);
    ref.render(f, cpu);
    JAGE_CHECK(max_diff(gpu, cpu) <= 2);
}

// The engine logo at rest is the whole drawing, byte for byte, and a step of its movement changes the strip's rows alone, as the reference draws them.
JAGE_TEST(gpu, the_logo_moves_its_strip_and_rests_as_the_whole_drawing) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    for (const sp::SplashStyle style : {sp::SplashStyle::LightOnDark, sp::SplashStyle::DarkOnLight})
        for (const auto& [w, h] : {std::pair<std::uint32_t, std::uint32_t>{640, 360}, {360, 640}}) {
            sp::SplashSettings s, still;
            s.style = still.style = style;
            still.animation = sp::SplashAnimation::Static;
            std::vector<std::string> issues;
            const sp::SplashImages images = sp::load_images(s, "", 360, issues), one = sp::load_images(still, "", 360, issues);
            JAGE_CHECK(issues.empty() && images.strip.image.width == images.engine.width && one.strip.image.width == 0);
            const sp::Timeline tl = sp::build_timeline(s);
            std::string error;
            std::unique_ptr<sp::Presenter> moving, standing;
            if (dev) {
                moving = std::make_unique<sp::Presenter>(*dev);
                standing = std::make_unique<sp::Presenter>(*dev);
                JAGE_CHECK(moving->init(s, images, error) && standing->init(still, one, error));
            }
            sp::ReferenceCompositor ref(s, images), ref_still(still, one);
            // at rest, two steps to the left, two to the right, at rest again
            for (const double t : {0.65, 0.87, 0.94, 1.22, 1.36, 1.75}) {
                const sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), t, -1, w, h), held = sp::evaluate(tl, still, one.sizes(), t, -1, w, h);
                std::vector<std::uint8_t> cpu, cpu_still, gpu, gpu_still;
                ref.render(f, cpu);
                ref_still.render(held, cpu_still);
                const bool rests = t < 0.7 || t > 1.68;
                JAGE_CHECK((f.engine_strip == 0) == rests && (cpu == cpu_still) == rests);
                // the strip lies between 0.52 and 0.63 of the dark drawing's height, 0.47 and 0.58 of the light one's
                const bool light = style == sp::SplashStyle::DarkOnLight;
                const double from = f.engine.rect.y0 + (light ? 0.47 : 0.52) * f.engine.rect.height(), to = f.engine.rect.y0 + (light ? 0.58 : 0.63) * f.engine.rect.height();
                std::size_t outside = 0;
                for (std::size_t i = 0; i < cpu.size(); ++i) {
                    const double y = static_cast<double>(i / 4 / w) + 0.5;
                    if (cpu[i] != cpu_still[i] && (y < from - 1 || y > to + 1)) ++outside;
                }
                JAGE_CHECK(outside == 0);
                if (!dev) continue;
                JAGE_CHECK(moving->render_to_image(f, gpu, error) && standing->render_to_image(held, gpu_still, error));
                const int diff = max_diff(gpu, cpu);
                if (diff > 2) std::printf("splash logo t=%.2f %ux%u: max difference %d\n", t, w, h, diff);
                JAGE_CHECK(diff <= 2 && (gpu == gpu_still) == rests);
            }
        }
}

JAGE_TEST(gpu, a_splash_without_a_background_image_makes_no_blur_pipeline) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    s.blur_background = true;
    images.background = {};
    images.background_portrait = {};
    sp::Presenter bare(*dev);
    std::string error;
    const std::uint64_t before = jage::rhi::compile_stats().pipelines;
    JAGE_CHECK(bare.init(s, images, error));
    const std::uint64_t bare_made = jage::rhi::compile_stats().pipelines - before;
    sp::SplashImages with_background;
    sp::test_configuration(s, with_background);
    s.blur_background = true;
    sp::Presenter blurred(*dev);
    JAGE_CHECK(blurred.init(s, with_background, error));
    const std::uint64_t blurred_made = jage::rhi::compile_stats().pipelines - before - bare_made;
    std::printf("splash init pipelines: %llu without a background image, %llu with one\n", static_cast<unsigned long long>(bare_made), static_cast<unsigned long long>(blurred_made));
    JAGE_CHECK(bare_made == 0 && blurred_made == 1);
}

// A census asks for the six stages in the device's own shader target, and that device's presenter draws its first frame with them.
namespace {
void census_and_first_frame(jage::rhi::Device& dev) {
    namespace sh = jage::shaders;
    const sh::Target target = jage::rhi::shader_target(dev);
    const jage::test::TempDir dir("splash-census");
    const std::string log = jage::platform::join(dir.path(), "requests.tsv");
    sh::set_request_log(log);
    sp::census_stages(dev);
    sh::set_request_log("");
    std::string text;
    JAGE_CHECK(jage::platform::read_text(log, text));
    std::size_t stages = 0, of_target = 0;
    for (std::size_t pos = 0; pos < text.size();) {
        const std::size_t end = std::min(text.find('\n', pos), text.size());
        const std::string_view line = std::string_view(text).substr(pos, end - pos);
        pos = end + 1;
        const std::size_t status = line.find('\t'), request = status == std::string_view::npos ? status : line.find('\t', status + 1);
        sh::CompileRequest req;
        if (request == std::string_view::npos || !sh::parse_request_line(line.substr(request + 1), req)) continue;
        ++stages;
        if (req.target == target) ++of_target;
        else std::printf("    splash census on a %s device asked for %s as %s\n", std::string(sh::target_name(target)).c_str(), req.entry.c_str(), std::string(sh::target_name(req.target)).c_str());
    }
    std::printf("    splash census on a %s device: %zu stages, %zu of its target\n", std::string(sh::target_name(target)).c_str(), stages, of_target);
    JAGE_CHECK(stages == 6 && of_target == 6);
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    sp::Presenter presenter(dev);
    std::string error;
    JAGE_CHECK(presenter.init(s, images, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    sp::ReferenceCompositor ref(s, images);
    const std::vector<bool> present = images.present();
    const sp::Timeline tl = sp::build_timeline(s, &present);
    const sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), 0.4, -1.0, 320, 180);
    std::vector<std::uint8_t> gpu, cpu;
    JAGE_CHECK(presenter.render_to_image(f, gpu, error));
    ref.render(f, cpu);
    const int diff = max_diff(gpu, cpu);
    if (diff > 2) std::printf("    splash first frame on a %s device: max difference %d\n", std::string(sh::target_name(target)).c_str(), diff);
    JAGE_CHECK(diff <= 2);
}
}  // namespace
JAGE_TEST(gpu, the_census_asks_for_the_stages_the_device_draws_the_splash_with) {
    if (auto dev = jage::test::create_native_device("splash-tests", true, "the splash census")) census_and_first_frame(*dev);
    if (auto dev = jage::test::create_gles_device(jage::rhi::DeviceClass::None, "the splash census")) census_and_first_frame(*dev);
}

// ---- the loading screen: where it sits, when it shows, the GPU pass against the reference, the status line ----
JAGE_TEST(loading, layout_timeline_and_settings) {
    // the bar min(0.6 W, 0.25 (W + H)) wide and 0.008 min(W, H) high around 0.88 H, the indicator above it, the status line below
    const sp::LoadingLayout l = sp::loading_layout(1280, 720);
    JAGE_CHECK(l.bar.width() == 500 && l.bar.x0 == 390 && l.bar.height() == 6 && near(0.5 * (l.bar.y0 + l.bar.y1), 0.88 * 720, 1.0));
    JAGE_CHECK(l.indicator_y + l.indicator_radius < l.bar.y0 && l.text_centre_y - 0.5 * l.text_height > l.bar.y1 && near(l.text_height, 22, 1e-9));
    // on by default, in the style's colour; a colour with alpha is the project's
    sp::SplashSettings s = logos_settings({2, 2});
    JAGE_CHECK(s.show_progress && s.loading_text && s.loading_image.empty());
    JAGE_CHECK(s.show_engine_status && s.start_status && s.start_line && s.minimum_seconds == 0.0f);
    JAGE_CHECK(sp::progress_rgb(s)[0] == 1.0);
    s.style = sp::SplashStyle::DarkOnLight;
    JAGE_CHECK(near(sp::progress_rgb(s)[0], 5.0 / 255.0, 1e-9));
    s.progress_color = jage::schema::Color{0.2f, 0.4f, 0.6f, 1.0f};
    JAGE_CHECK(near(sp::progress_rgb(s)[1], 0.4, 1e-6));
    js::Value v = sp::settings_to_json(s);
    std::string error;
    JAGE_CHECK(sp::set_field(v, "show_progress", js::Value(false), error) && sp::set_field(v, "loading_image", js::Value("assets/loading.png"), error));
    sp::SplashSettings back;
    std::vector<std::string> issues;
    JAGE_CHECK(sp::settings_from_json(v, back, issues) && !back.show_progress && jage::schema::intern_text(back.loading_image) == "assets/loading.png");
    // nothing of it while the logos run, all of it 0.3 s after them, and the final fade takes it away with the splash
    const sp::Timeline tl = sp::build_timeline(s);
    const sp::ImageSizes sizes;
    JAGE_CHECK(sp::evaluate(tl, s, sizes, tl.total - 0.1, -1, 320, 180).loading.alpha == 0);
    JAGE_CHECK(near(sp::evaluate(tl, s, sizes, tl.total + 0.15, -1, 320, 180).loading.alpha, 0.5, 1e-9));
    sp::FrameParams f = sp::evaluate(tl, s, sizes, tl.total + 2.25, tl.total + 2.0, 320, 180);
    f.loading.progress = 0.4;
    JAGE_CHECK(f.loading.alpha == 1 && near(f.loading.time, 2.25, 1e-9) && near(f.scene_weight, 0.5, 1e-9));
    // the start: no ring, no bar and no loading image, only the thin line and the calm line under the held engine logo
    const sp::FrameParams held = sp::evaluate(tl, s, sizes_of({{512, 256}, {256, 256}}), tl.total + 1.0, -1, 320, 180);
    JAGE_CHECK(held.loading.start && held.engine.visible);
    sp::FrameParams held_shown = held;
    held_shown.loading.progress = 0.4;
    held_shown.loading.text_width = 60;
    held_shown.loading.text_height = 9;
    const sp::LoadingParts start = sp::loading_parts(s, held_shown, true, true);
    JAGE_CHECK(start.any() && start.bar && start.text && !start.indicator && !start.image && start.bar_alpha == sp::kStartLineAlpha && start.text_alpha == sp::kStartTextAlpha);
    JAGE_CHECK(start.layout.bar.y0 > held.engine.rect.y1 && start.text_rect.y0 > start.layout.bar.y1 && start.layout.bar.height() >= 1 && start.layout.bar.width() < 0.2 * 320);
    sp::SplashSettings quiet = s;
    quiet.start_status = false;
    quiet.start_line = false;
    JAGE_CHECK(!sp::loading_parts(quiet, held_shown, true, true).any());
    // a loading screen in play keeps the ring, the bar and the image
    f.loading.start = false;
    const sp::LoadingParts parts = sp::loading_parts(s, f, false, false);
    JAGE_CHECK(parts.any() && parts.bar && parts.indicator && !parts.text && !parts.image && near(parts.visible, 0.5, 1e-9) && parts.bar_alpha == 1);
    // switched off and without an image there is no pass; a start that never waits past its logos shows none either
    JAGE_CHECK(!sp::loading_parts(back, f, false, false).any() && sp::loading_parts(back, f, true, false).any());
    JAGE_CHECK(sp::evaluate(tl, s, sizes, tl.total + 0.25, 0.0, 320, 180).loading.alpha == 0);
}

JAGE_TEST(loading, gpu_pass_matches_reference_and_moves) {
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    // a loading image with a transparent half, and a status line in the engine's default font
    images.loading = images.logos[0];
    for (std::size_t i = 3; i < images.loading.pixels.size() / 2; i += 4) images.loading.pixels[i] = 0;
    s.loading_image = jage::schema::intern("generated/loading.png");
    std::string error;
    JAGE_CHECK(sp::draw_status(s, "", "Preparing shaders 12 / 40", 320, 180, images, error));
    // the engine's faces open by script: a Latin line reads Roboto alone, Han text opens its face then
    sp::StatusLine line;
    jage::assets::Image drawn;
    JAGE_CHECK(line.open("", error) && line.render("Verifying files 3 / 9", 14, 288, drawn) && line.faces_open() == 1);
    JAGE_CHECK(line.render("Verifying files \xe8\xaf\xbb\xe5\x8f\x96", 14, 288, drawn) && line.faces_open() == 2);
    JAGE_CHECK(images.status.height == 14 && images.status.width > 60 && images.status.width <= 288);
    const std::size_t inked = static_cast<std::size_t>(std::count_if(images.status.pixels.begin(), images.status.pixels.end(), [](std::uint8_t p) { return p == 0; }));
    JAGE_CHECK(inked > images.status.pixels.size() / 8 && *std::max_element(images.status.pixels.begin(), images.status.pixels.end()) == 255);
    const std::vector<bool> present = images.present();
    const sp::Timeline tl = sp::build_timeline(s, &present);
    auto waiting = [&](double seconds, double progress, bool start = false) {
        sp::FrameParams f = sp::evaluate(tl, s, images.sizes(), tl.total + seconds, -1, 320, 180);
        f.loading.start = start;  // false: a loading screen in play
        f.loading.progress = progress;
        f.loading.text_width = images.status.width;
        f.loading.text_height = images.status.height;
        return f;
    };
    sp::ReferenceCompositor ref(s, images);
    std::vector<std::uint8_t> early, later, filled;
    ref.render(waiting(1.0, 0.4), early);
    ref.render(waiting(1.05, 0.4), later);
    ref.render(waiting(1.0, 0.9), filled);
    // the indicator turns between two frames 50 ms apart, and the bar grows with the progress
    JAGE_CHECK(early != later && early != filled);
    const sp::LoadingLayout l = sp::loading_layout(320, 180);
    auto pixel = [&](const std::vector<std::uint8_t>& image, double x, double y) { return &image[(static_cast<std::size_t>(y) * 320 + static_cast<std::size_t>(x)) * 4]; };
    const double bar_y = 0.5 * (l.bar.y0 + l.bar.y1), at_70 = l.bar.x0 + 0.7 * l.bar.width();
    JAGE_CHECK(pixel(filled, at_70, bar_y)[1] == 255 && pixel(early, at_70, bar_y)[1] < 255 && pixel(early, l.bar.x0 + 0.2 * l.bar.width(), bar_y)[1] == 255);
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::Presenter presenter(*dev);
    JAGE_CHECK(presenter.init(s, images, error));
    // the start draws the thin line and the calm status line under the held engine logo, without ring or image
    std::vector<std::uint8_t> calm;
    ref.render(waiting(1.0, 0.4, true), calm);
    const sp::LoadingParts start = sp::loading_parts(s, waiting(1.0, 0.4, true), true, true);
    JAGE_CHECK(start.bar && start.text && !start.indicator && !start.image && calm != early);
    const double line_y = 0.5 * (start.layout.bar.y0 + start.layout.bar.y1);
    JAGE_CHECK(pixel(calm, start.layout.bar.x0 + 0.2 * start.layout.bar.width(), line_y)[1] > pixel(calm, start.layout.bar.x0 + 0.8 * start.layout.bar.width(), line_y)[1]);
    for (const sp::FrameParams& f : {waiting(0.15, 0.1), waiting(1.0, 0.4), waiting(1.05, 0.9), waiting(0.15, 0.1, true), waiting(1.0, 0.4, true)}) {
        std::vector<std::uint8_t> a, b, cpu;
        JAGE_CHECK(presenter.render_to_image(f, a, error) && presenter.render_to_image(f, b, error));
        ref.render(f, cpu);
        JAGE_CHECK(a == b);
        const int diff = max_diff(a, cpu);
        if (diff > 2) std::printf("loading gpu t=%.2f: max difference %d\n", f.loading.time, diff);
        JAGE_CHECK(diff <= 2);
    }
    JAGE_CHECK(presenter.stats().loading_passes == 10);

    // made beside the frames, the start's lines come with a later picture, and the thread that draws makes none of their program
    jage::rhi::set_lazy_pipelines_off_frame(*dev, true);
    {
        sp::Presenter beside(*dev);
        JAGE_CHECK(beside.init(s, images, error));
        (void)jage::rhi::take_noted_objects();
        jage::rhi::note_objects(true);
        beside.prepare_loading_beside(jage::rhi::Format::RGBA8Unorm);
        std::vector<std::uint8_t> last;
        for (const jage::test::HangDeadline deadline(120); beside.stats().loading_passes == 0 && beside.loading_error().empty() && deadline.open();) JAGE_CHECK(beside.render_to_image(waiting(1.0, 0.4, true), last, error));
        std::size_t here = 0, there = 0;
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
            if ((o.kind == "shader" && o.name.starts_with("splash ")) || (o.kind == "pipeline" && o.name == "splash-loading")) ++(o.thread == jage::platform::current_thread_id() ? here : there);
        jage::rhi::note_objects(false);
        std::printf("the loading pass beside the frames: %zu of its objects made by the frames, %zu beside them\n", here, there);
        JAGE_CHECK(beside.loading_error().empty() && here == 0 && there == 3 && max_diff(last, calm) <= 2);
    }
    jage::rhi::set_lazy_pipelines_off_frame(*dev, false);
}

struct StoreBack {
    std::string cache = jage::shaders::cache_directory(), shipped = jage::shaders::shipped_directory();
    ~StoreBack() { jage::shaders::set_cache_directory(cache); jage::shaders::set_shipped_directory(shipped); }
};

// With no stage of it stored the splash shows its colour at once, no frame waits for a compile, and a later picture has the logos.
JAGE_TEST(loading, a_splash_that_nothing_holds_compiled_shows_its_colour_until_it_is) {
    if (!jage::shaders::compiler_available()) { std::printf("    this program compiles no shader\n"); return; }
    auto dev = jage::test::create_native_device("splash-tests", true, "the splash's stages");
    if (!dev) return;
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    const std::vector<bool> present = images.present();
    const sp::Timeline timeline = sp::build_timeline(s, &present);
    const sp::FrameParams f = sp::evaluate(timeline, s, images.sizes(), 1.0, -1, 320, 180);
    const StoreBack back;
    const jage::test::TempDir store("splash-empty-store", false);
    jage::shaders::set_cache_directory(store.child("cache"));
    jage::shaders::set_shipped_directory(store.child("set"));
    jage::rhi::set_lazy_pipelines_off_frame(*dev, true);
    {
        jage::test::MakersHeld held(*dev);
        sp::Presenter presenter(*dev);
        jage::core::reset_frame_load_waits();
        const jage::core::FrameThread frame("splash test");
        const std::uint64_t compiled = jage::shaders::compiled_here();
        std::string error;
        std::vector<std::uint8_t> first, later, cpu;
        JAGE_CHECK(presenter.init_beside(s, images, jage::rhi::Format::RGBA8Unorm, error) && presenter.stages_pending());
        JAGE_CHECK(presenter.render_to_image(f, first, error) && presenter.stats().colour_passes == 1 && presenter.stats().composite_passes == 0);
        held.release();
        const std::array<double, 3> colour = sp::background_rgb(s);
        std::size_t other = 0;
        for (std::size_t i = 0; i < first.size(); ++i)
            if (i % 4 != 3 && std::fabs(first[i] - colour[i % 4] * 255.0) > 1.0) ++other;
        JAGE_CHECK(!first.empty() && other == 0);
        for (const jage::test::HangDeadline deadline(120); presenter.stages_pending() && deadline.open();) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        JAGE_CHECK(presenter.render_to_image(f, later, error) && presenter.loading_error().empty() && presenter.stats().composite_passes == 1);
        sp::ReferenceCompositor(s, images).render(f, cpu);
        const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
        std::printf("    %llu stages compiled beside the frames, %llu waits, the picture %d from the reference\n", static_cast<unsigned long long>(jage::shaders::compiled_here() - compiled),
                    static_cast<unsigned long long>(waits.count), max_diff(later, cpu));
        JAGE_CHECK(jage::shaders::compiled_here() - compiled == 4 && waits.count == 0 && max_diff(later, cpu) <= 2);
    }
    jage::rhi::set_lazy_pipelines_off_frame(*dev, false);
}

// An engine brings the splash compiled: with an empty store its first picture and its loading pass are answered by that set.
JAGE_TEST(loading, the_engines_own_set_answers_every_stage_of_the_splash) {
    const std::string set = JAGE_TEST_SHIPPED_SHADERS;
    if (!jage::platform::exists(jage::platform::join(set, "start.stamp"))) { std::printf("    this build makes no set: it has no compiler for its target\n"); return; }
    auto dev = jage::test::create_native_device("splash-tests", true, "the splash's stages");
    if (!dev) return;
    sp::SplashSettings s;
    sp::SplashImages images;
    sp::test_configuration(s, images);
    const StoreBack back;
    const jage::test::TempDir store("splash-own-set", false);
    jage::shaders::set_cache_directory(store.path());
    jage::shaders::set_shipped_directory(set);
    const std::uint64_t compiled = jage::shaders::cache_misses(), answered = jage::shaders::shipped_hits();
    sp::Presenter presenter(*dev);
    std::string error;
    JAGE_CHECK(presenter.init(s, images, error) && presenter.prepare_loading(jage::rhi::Format::RGBA8Unorm, error));
    const std::uint64_t asked = jage::shaders::shipped_hits() - answered, made = jage::shaders::cache_misses() - compiled;
    std::printf("    %llu stages from the set, %llu compiled\n", static_cast<unsigned long long>(asked), static_cast<unsigned long long>(made));
    JAGE_CHECK(made == 0 && asked == sp::stage_names().size());
}

// ---- boot: first frame first, loader behind, slow load holds, fade into the scene --------------------------
JAGE_TEST(boot, first_frame_slow_load_and_fade) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    sp::BootDesc bd;
    sp::test_configuration(bd.settings, bd.images);
    double now = 0;
    bd.clock = [&now] { return static_cast<std::int64_t>(std::llround(now * 1e9)); };
    std::atomic<bool> release{false};
    bd.load = [&release](std::string&, const std::atomic<bool>& cancel) { while (!release.load() && !cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); return release.load(); };
    bool prepared = false;
    bd.prepare = [&prepared](std::string&) { prepared = true; return true; };
    bd.render_scene = [](jage::rendergraph::Graph& g, jage::rendergraph::TextureId target, std::uint32_t, std::uint32_t) {
        jage::rendergraph::PassDesc p;
        p.name = "test-scene";
        jage::rendergraph::PassAttachment a{target, {}};
        a.clear[0] = 0.0f; a.clear[1] = 1.0f; a.clear[2] = 0.0f; a.clear[3] = 1.0f;
        p.colors = {a};
        p.execute = [](jage::rendergraph::PassContext&) {};
        (void)g.add_pass(std::move(p));
    };
    sp::Boot boot(*dev, std::move(bd));
    std::string error;
    JAGE_CHECK(boot.start_offscreen(160, 90, error));
    // the first presented frame is the splash, before the loader started
    JAGE_CHECK(boot.report().frames == 1 && boot.report().first_present_ns >= 0 && boot.report().load_started_ns >= boot.report().first_present_ns);
    JAGE_CHECK(!boot.pixels().empty() && boot.last_frame().time == 0 && boot.last_frame().phase == sp::Phase::Logos);
    const auto first = pixel(boot.pixels(), 160, 2, 2);
    JAGE_CHECK(first[0] + first[1] + first[2] > 0);
    // a slow scene: 8 s of loading behind a 6 s splash
    std::vector<std::uint8_t> holding_a, moving, holding_b;
    while (now < 8.0) {
        now += 0.25;
        if (now >= 8.0) { release.store(true); while (!boot.loaded()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        JAGE_CHECK(boot.frame(error));
        if (near(now, 6.5, 1e-9)) holding_a = boot.pixels();
        if (near(now, 7.0, 1e-9)) moving = boot.pixels();
        if (near(now, 7.75, 1e-9)) { holding_b = boot.pixels(); JAGE_CHECK(boot.last_frame().phase == sp::Phase::Holding); }
    }
    // one phase: the engine logo is held while the scene loads, moves again 6 s after the first time and rests as before
    JAGE_CHECK(holding_a == holding_b && moving != holding_a && boot.last_frame().engine.visible && boot.last_frame().engine.alpha == 1);
    JAGE_CHECK(prepared && near(boot.last_frame().fade_start, 8.0, 1e-9) && boot.last_frame().phase == sp::Phase::Fading);
    while (!boot.finished()) { now += 0.25; JAGE_CHECK(boot.frame(error)); }
    const auto last = pixel(boot.pixels(), 160, 80, 45);
    JAGE_CHECK(last[0] == 0 && last[1] == 255 && last[2] == 0);  // the scene, fully faded in
    JAGE_CHECK(boot.report().done_ns >= boot.report().fade_started_ns && boot.report().fade_started_ns >= boot.report().prepared_ns);
    const js::Value report = boot.report().to_json();
    JAGE_CHECK(report.find("first_present_ms") != nullptr && report.find("frames")->as_int() == static_cast<std::int64_t>(boot.report().frames));
}

// a Boot destroyed while its loader waits cancels it; a false load or prepare is a failed boot with its error
JAGE_TEST(boot, cancel_and_failed_load) {
    auto dev = jage::test::create_native_device("splash-tests", true, "splash GPU presenter");
    if (!dev) return;
    std::atomic<bool> saw_cancel{false};
    {
        sp::BootDesc bd;
        sp::test_configuration(bd.settings, bd.images);
        bd.load = [&saw_cancel](std::string&, const std::atomic<bool>& cancel) { while (!cancel.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); saw_cancel.store(true); return false; };
        sp::Boot boot(*dev, std::move(bd));
        std::string error;
        JAGE_CHECK(boot.start_offscreen(32, 18, error) && !boot.loaded());
    }  // the destructor cancels and joins
    JAGE_CHECK(saw_cancel.load());
    // the failed boot of one BootDesc: frame() reports `expected` in the boot error and in the report
    auto fails_with = [&dev](sp::BootDesc bd, const char* expected) {
        sp::test_configuration(bd.settings, bd.images);
        sp::Boot boot(*dev, std::move(bd));
        std::string error;
        if (!boot.start_offscreen(32, 18, error)) return false;
        while (!boot.loaded()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        bool failed = false;
        for (int i = 0; i < 4 && !failed; ++i) failed = !boot.frame(error);  // the load lands in one frame, prepare in the same
        return failed && !boot.report().load_ok && boot.report().error.find(expected) != std::string::npos && error.find(expected) != std::string::npos;
    };
    sp::BootDesc load_fails;
    load_fails.load = [](std::string& e, const std::atomic<bool>&) { e = "scene file corrupt"; return false; };
    JAGE_CHECK(fails_with(std::move(load_fails), "scene file corrupt"));
    sp::BootDesc load_silent;
    load_silent.load = [](std::string&, const std::atomic<bool>&) { return false; };
    JAGE_CHECK(fails_with(std::move(load_silent), "load returned false"));
    sp::BootDesc prepare_fails;
    prepare_fails.load = [](std::string&, const std::atomic<bool>&) { return true; };
    prepare_fails.prepare = [](std::string& e) { e = "mesh upload failed"; return false; };
    JAGE_CHECK(fails_with(std::move(prepare_fails), "mesh upload failed"));
    // a loader thread the system refuses (a stack no address space has) fails the start with an error, and nothing waits on it
    {
        sp::BootDesc bd;
        sp::test_configuration(bd.settings, bd.images);
        bool ran = false;
        bd.load = [&ran](std::string&, const std::atomic<bool>&) { ran = true; return true; };
        bd.loader_stack_bytes = std::size_t{1} << 62;
        sp::Boot boot(*dev, std::move(bd));
        std::string error;
        JAGE_CHECK(!boot.start_offscreen(32, 18, error) && error == "first scene failed to load: the loader thread could not start");
        JAGE_CHECK(!boot.report().load_ok && boot.report().error == "the loader thread could not start" && !boot.loaded());
        JAGE_CHECK(!ran);
    }  // the destructor has no thread to join
#if JAGE_HAS_EXCEPTIONS
    sp::BootDesc load_throws;
    load_throws.load = [](std::string&, const std::atomic<bool>&) -> bool { throw std::runtime_error("scene file unreadable"); };
    JAGE_CHECK(fails_with(std::move(load_throws), "exception: scene file unreadable"));
    sp::BootDesc prepare_throws;
    prepare_throws.load = [](std::string&, const std::atomic<bool>&) { return true; };
    prepare_throws.prepare = [](std::string&) -> bool { throw std::runtime_error("device lost"); };
    JAGE_CHECK(fails_with(std::move(prepare_throws), "exception: device lost"));
#endif
}

// ---- CLI twin -----------------------------------------------------------------------------------------------
JAGE_TEST(cli, preview_and_render) {
    const jage::test::TempDir dir_tmp_1("splash-cli", false);
    const std::string& dir = dir_tmp_1.path();  // per process: presets and worktrees run this suite at the same time
    (void)jage::platform::create_directories(dir);
    jage::platform::ProcessResult r;
    const std::string_view preview[] = {"splash", "preview", "test", "--size", "160x90", "--times", "0.4,6.1", "--scene-ready", "0", "--out", dir};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, preview, r));
    js::Value out;
    js::ParseError perr;
    JAGE_CHECK(js::parse(r.stdout_text, out, perr) && out.find("timeline")->find("total")->as_double() == 6.0 && out.find("frames")->as_array().size() == 2);
    JAGE_CHECK(out.find("frames")->as_array()[1].find("phase")->as_string() == "fading");
    std::vector<std::uint8_t> png;
    JAGE_CHECK(jage::platform::read_file(jage::platform::join(dir, "splash-000.400.png"), png) && !png.empty());
    // the GPU twin writes the same frames, compared against the reference (exit 1 above 2 per channel)
    if (jage::test::require_native_backend("splash GPU CLI render")) {
        const std::string gpu_dir = jage::platform::join(dir, "gpu");
        const std::string_view render[] = {"splash", "render", "test", "--out", gpu_dir, "--size", "160x90", "--times", "1.0", "--compare"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, r));
        std::vector<std::uint8_t> a;
        JAGE_CHECK(jage::platform::read_file(jage::platform::join(gpu_dir, "splash-001.000.png"), a));
    }
    (void)jage::platform::remove_directory(dir);
}

// The engine's step words show by default; a project turns them off, the game's own text always shows.
JAGE_TEST(loading, the_engine_step_words_show_unless_the_project_turns_them_off_and_the_game_text_always) {
    sp::SplashSettings s = logos_settings({2, 2});
    JAGE_CHECK(sp::loading_status(s, "", "Loading game") == "Loading game");
    JAGE_CHECK(sp::loading_status(s, "Building the world", "Loading game") == "Building the world");
    s.show_engine_status = false;
    JAGE_CHECK(sp::loading_status(s, "", "Loading game").empty());
    JAGE_CHECK(sp::loading_status(s, "Building the world", "Loading game") == "Building the world");
    js::Value v = sp::settings_to_json(sp::SplashSettings{});
    std::string error;
    JAGE_CHECK(sp::set_field(v, "start_status", js::Value(false), error) && sp::set_field(v, "start_line", js::Value(false), error) && sp::set_field(v, "minimum_seconds", js::Value(3.0), error));
    js::Value too_long = v;
    JAGE_CHECK(!sp::set_field(too_long, "minimum_seconds", js::Value(31.0), error));
    sp::SplashSettings back;
    std::vector<std::string> issues;
    JAGE_CHECK(sp::settings_from_json(v, back, issues) && !back.start_status && !back.start_line && back.minimum_seconds == 3.0f);
    // the start line's progress eases toward the load and never goes back
    JAGE_CHECK(sp::ease_progress(-1, -1, 0.1) < 0 && sp::ease_progress(0.0, 1.0, 0.0) == 0.0);
    const double once = sp::ease_progress(0.0, 1.0, sp::kStartLineEaseSeconds);
    JAGE_CHECK(near(once, 1.0 - std::exp(-1.0), 1e-12) && sp::ease_progress(0.5, 0.2, 0.5) == 0.5 && sp::ease_progress(0.9, 1.0, 10.0) <= 1.0);
}
