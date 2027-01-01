#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/text_layout.hpp"

namespace {
namespace ui = jage::ui;
namespace p = jage::platform;

std::shared_ptr<ui::FontSet> make_test_fonts() {
    auto fonts = std::make_shared<ui::FontSet>();
    std::string err;
    (void)ui::load_default_fonts(*fonts, err, JAGE_UI_CHROME_FONTS);
    if (fonts->count() == 0) {
        std::vector<std::uint8_t> bytes;
        const std::string path = std::string(JAGE_UI_CHROME_FONTS) + "/" + std::string(ui::kChromeLatinFont);
        if (p::read_file(path, bytes)) (void)ui::load_font_face(*fonts, "Roboto", bytes, {}, 32.0f, err);
    }
    return fonts;
}

bool draw_lists_differ(const ui::DrawList& a, const ui::DrawList& b) {
    if (a.vertices().size() != b.vertices().size()) return true;
    return std::memcmp(a.vertices().data(), b.vertices().data(), a.vertices().size() * sizeof(ui::CanvasVertex)) != 0;
}

std::string alt_key_label(p::Key k) {
    if (k == p::Key::Y) return "Z";
    if (k == p::Key::Z) return "Y";
    return p::backend::english_key_label(k);
}

}  // namespace

JAGE_TEST(input_glyph, every_builtin_set_draws_every_glyph_it_names) {
    JAGE_CHECK(ui::element_type_info("InputGlyph") != nullptr && ui::element_type_info("InputGlyph")->leaf && !ui::element_type_info("InputGlyph")->focusable);
    JAGE_CHECK(ui::element_type_info("InputPrompt") != nullptr && !ui::element_type_info("InputPrompt")->leaf && !ui::element_type_info("InputPrompt")->focusable);
    const auto sets = ui::builtin_glyph_sets();
    JAGE_CHECK(sets.size() == 2 && sets[0] == "keyboard-mouse" && sets[1] == "letters");

    auto fonts = make_test_fonts();
    ui::DrawList dl;

    const ui::GlyphSet& km = ui::builtin_glyph_set("keyboard-mouse");
    JAGE_CHECK(km.name() == "keyboard-mouse");
    for (int k = 1; k < static_cast<int>(p::Key::Count); ++k) {
        const ui::GlyphId id = ui::key_glyph(static_cast<p::Key>(k));
        JAGE_CHECK(km.has(id) && !ui::glyph_name(id).empty() && ui::glyph_named(ui::glyph_name(id)) == id);
        JAGE_CHECK(!km.text(id).empty());
        const std::size_t before = dl.vertices().size();
        ui::draw_glyph(dl, *fonts, km, id, ui::Rect{0, 0, 48, 32}, ui::GlyphStyle{});
        JAGE_CHECK(dl.vertices().size() > before);
    }
    for (std::uint16_t m = static_cast<std::uint16_t>(ui::GlyphId::MouseLeft); m <= static_cast<std::uint16_t>(ui::GlyphId::MouseWheelX); ++m) {
        const auto id = static_cast<ui::GlyphId>(m);
        JAGE_CHECK(km.has(id) && !ui::glyph_name(id).empty() && ui::glyph_named(ui::glyph_name(id)) == id);
        JAGE_CHECK(!km.text(id).empty());
        const std::size_t before = dl.vertices().size();
        ui::draw_glyph(dl, *fonts, km, id, ui::Rect{0, 0, 32, 32}, ui::GlyphStyle{});
        JAGE_CHECK(dl.vertices().size() > before);
    }

    const ui::GlyphSet& letters = ui::builtin_glyph_set("letters");
    JAGE_CHECK(letters.name() == "letters");
    int pad_count = 0;
    for (std::uint16_t g = static_cast<std::uint16_t>(ui::GlyphId::PadSouth); g <= static_cast<std::uint16_t>(ui::GlyphId::PadRightStickRight); ++g) {
        const auto id = static_cast<ui::GlyphId>(g);
        JAGE_CHECK(letters.has(id) && !ui::glyph_name(id).empty() && ui::glyph_named(ui::glyph_name(id)) == id);
        JAGE_CHECK(!letters.text(id).empty());
        const std::size_t before = dl.vertices().size();
        ui::draw_glyph(dl, *fonts, letters, id, ui::Rect{0, 0, 48, 32}, ui::GlyphStyle{});
        JAGE_CHECK(dl.vertices().size() > before);
        ++pad_count;
    }
    JAGE_CHECK(pad_count == 34);
}

JAGE_TEST(input_glyph, every_device_class_resolves_a_defined_fallback_in_e3) {
    ui::reset_glyph_sets();
    auto fonts = make_test_fonts();
    ui::DrawList dl;

    int diag_errors = 0;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity >= jage::core::Severity::Warning) ++(*static_cast<int*>(user));
    };
    jage::core::set_diagnostic_listener(on_diag, &diag_errors, nullptr);

    for (std::uint8_t c = 0; c < static_cast<std::uint8_t>(p::DeviceClass::Count); ++c) {
        const auto cls = static_cast<p::DeviceClass>(c);
        const ui::GlyphSet& set = ui::glyph_set(cls);
        if (cls == p::DeviceClass::KeyboardMouse) {
            JAGE_CHECK(set.name() == "keyboard-mouse");
            JAGE_CHECK(set.has(ui::key_glyph(p::Key::Space)));
        } else if (cls == p::DeviceClass::Touch || cls == p::DeviceClass::None) {
            JAGE_CHECK(!set.has(ui::GlyphId::TouchTap));
            JAGE_CHECK(set.def(ui::GlyphId::TouchTap).form == ui::GlyphForm::Text);
            JAGE_CHECK(!set.text(ui::GlyphId::TouchTap).empty());
            const std::size_t before = dl.vertices().size();
            ui::draw_glyph(dl, *fonts, set, ui::GlyphId::TouchTap, ui::Rect{0, 0, 48, 24}, ui::GlyphStyle{});
            JAGE_CHECK(dl.vertices().size() > before);
        } else {
            JAGE_CHECK(set.name() == "letters");
            JAGE_CHECK(set.has(ui::GlyphId::PadSouth) && set.has(ui::GlyphId::PadLeftShoulder));
            JAGE_CHECK(set.text(ui::GlyphId::PadSouth) == "A" && set.text(ui::GlyphId::PadLeftShoulder) == "LB");
            const std::size_t b1 = dl.vertices().size();
            ui::draw_glyph(dl, *fonts, set, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, ui::GlyphStyle{});
            JAGE_CHECK(dl.vertices().size() > b1);
            const std::size_t b2 = dl.vertices().size();
            ui::draw_glyph(dl, *fonts, set, ui::GlyphId::PadLeftShoulder, ui::Rect{0, 0, 48, 32}, ui::GlyphStyle{});
            JAGE_CHECK(dl.vertices().size() > b2);
        }
    }
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(diag_errors == 0);
}

JAGE_TEST(input_glyph, device_class_attribute_does_not_collide_with_uss_class) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(
        "<UI><VisualElement style=\"flex-direction: row; align-items: flex-start\">"
        "<InputGlyph name=\"pinned\" class=\"hud-key\" glyph-keyboard=\"key/space\" glyph-gamepad=\"pad/south\" device-class=\"gamepad-letters\"/>"
        "<InputGlyph name=\"active\" class=\"hud-active\" glyph-keyboard=\"key/space\" glyph-gamepad=\"pad/south\" device-class=\"active\"/>"
        "</VisualElement></UI>"));
    JAGE_CHECK(doc.issues().empty());
    ui::Element* el1 = doc.find("pinned");
    ui::Element* el2 = doc.find("active");
    JAGE_CHECK(el1 != nullptr && el2 != nullptr);
    JAGE_CHECK(el1->has_class("hud-key") && !el1->has_class("gamepad-letters"));
    JAGE_CHECK(el2->has_class("hud-active") && !el2->has_class("active"));

    doc.set_measure(painter.measure());
    doc.set_size(400, 120);
    (void)doc.update();

    // pinned element paints pad/south (aspect 1.0) while active paints key/space (wide aspect 1.75)
    JAGE_CHECK(el1->box().world.width < el2->box().world.width);
    ui::DrawList dl_kb;
    painter.paint(doc, dl_kb);
    JAGE_CHECK(!dl_kb.vertices().empty());

    // actuate letter pad: active element changes to pad/south (width matches pinned element)
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    JAGE_CHECK(doc.update());
    JAGE_CHECK(std::fabs(el1->box().world.width - el2->box().world.width) < 0.5f);
    ui::DrawList dl_pad;
    painter.paint(doc, dl_pad);
    JAGE_CHECK(draw_lists_differ(dl_kb, dl_pad));

    // invalid device-class reports a markup validation issue
    ui::Document bad;
    (void)bad.load_markup("<UI><InputGlyph glyph=\"key/e\" device-class=\"bogus-device\"/></UI>");
    JAGE_CHECK(!bad.issues().empty());

    p::reset_injected_input();
    (void)p::poll_events(evs);
}

JAGE_TEST(input_glyph, a_missing_glyph_falls_back_to_text) {
    auto fonts = make_test_fonts();
    ui::DrawList dl;
    const ui::GlyphSet& empty = ui::builtin_glyph_set("nonexistent");
    JAGE_CHECK(!empty.has(ui::GlyphId::PadSouth) && empty.def(ui::GlyphId::PadSouth).form == ui::GlyphForm::Text);
    JAGE_CHECK(empty.text(ui::GlyphId::PadSouth) == "A");
    ui::draw_glyph(dl, *fonts, empty, ui::GlyphId::PadSouth, ui::Rect{0, 0, 40, 24}, ui::GlyphStyle{});
    JAGE_CHECK(!dl.vertices().empty());

    // unknown glyph name in markup reports validation issue and still draws text fallback
    ui::Document doc;
    (void)doc.load_markup("<UI><InputGlyph name=\"u\" glyph=\"unknown/custom\"/></UI>");
    JAGE_CHECK(!doc.issues().empty());
    ui::Painter painter(fonts);
    doc.set_measure(painter.measure());
    doc.set_size(200, 80);
    (void)doc.update();
    ui::DrawList udl;
    painter.paint(doc, udl);
    JAGE_CHECK(!udl.vertices().empty());
}

JAGE_TEST(input_glyph, the_element_follows_the_class_in_the_same_update) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><InputPrompt name=\"p\" glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/south\" text=\"Interact\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(400, 100);
    (void)doc.update();
    fonts->settle();
    ui::DrawList dl1;
    painter.paint(doc, dl1);

    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(evs);
    JAGE_CHECK(doc.update());
    fonts->settle();
    ui::DrawList dl2;
    painter.paint(doc, dl2);
    JAGE_CHECK(draw_lists_differ(dl1, dl2));

    p::reset_injected_input();
    (void)p::poll_events(evs);
}

JAGE_TEST(input_glyph, steady_state_builds_nothing) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    std::string markup = "<UI><VisualElement style=\"flex-direction: column\">";
    for (int i = 0; i < 20; ++i)
        markup += "<InputPrompt glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/south\" text=\"Action\"/>";
    markup += "</VisualElement></UI>";

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup(markup));
    doc.set_measure(painter.measure());
    doc.set_size(400, 800);
    (void)doc.update();
    fonts->settle();
    ui::DrawList dl;
    painter.paint(doc, dl);
    fonts->settle();
    // second paint warms DrawList capacity
    dl.clear();
    painter.paint(doc, dl);
    const std::size_t vcap = dl.vertices().capacity();
    const std::size_t icap = dl.indices().capacity();
    const std::size_t bcap = dl.batches().capacity();

    ui::reset_input_glyph_stats();
    for (int i = 0; i < 1000; ++i) {
        JAGE_CHECK(!doc.update());
        dl.clear();
        painter.paint(doc, dl);
    }
    const ui::InputGlyphStats st = ui::input_glyph_stats();
    JAGE_CHECK(st.label_builds == 0 && st.relayouts == 0);
    JAGE_CHECK(dl.vertices().capacity() == vcap && dl.indices().capacity() == icap && dl.batches().capacity() == bcap);
}

JAGE_TEST(input_glyph, paint_cost) {
    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);

    // compare batch count with vs without glyphs in one document
    ui::Document doc_no_glyphs;
    JAGE_CHECK(doc_no_glyphs.load_markup("<UI><VisualElement><Label text=\"Interact\"/><Label text=\"Jump\"/></VisualElement></UI>"));
    doc_no_glyphs.set_measure(painter.measure());
    doc_no_glyphs.set_size(400, 200);
    (void)doc_no_glyphs.update();
    fonts->settle();
    ui::DrawList dl_plain;
    painter.paint(doc_no_glyphs, dl_plain);

    ui::Document doc_with_glyphs;
    JAGE_CHECK(doc_with_glyphs.load_markup(
        "<UI><VisualElement>"
        "<InputPrompt glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/south\" text=\"Interact\"/>"
        "<InputPrompt glyph-keyboard=\"key/space\" glyph-gamepad=\"pad/west\" text=\"Jump\"/>"
        "</VisualElement></UI>"));
    doc_with_glyphs.set_measure(painter.measure());
    doc_with_glyphs.set_size(400, 200);
    (void)doc_with_glyphs.update();
    fonts->settle();
    ui::DrawList dl_glyphs;
    painter.paint(doc_with_glyphs, dl_glyphs);
    // vector glyphs use only solid/rounded primitives + existing font atlas: no extra batch kinds
    JAGE_CHECK(dl_glyphs.batches().size() <= dl_plain.batches().size() + 4);

    // time 1000 cached vector glyph paints
    const ui::GlyphSet& letters = ui::builtin_glyph_set("letters");
    ui::TextBlock cached_a;
    ui::detail::build_glyph_label_block("A", *fonts, 32.0f, 28.0f, {}, cached_a);
    fonts->settle();
    (void)ui::fill_pending(cached_a, *fonts);
    ui::DrawList bench;
    const ui::GlyphStyle style{ui::Color{1, 1, 1, 1}, ui::Color{0.2f, 0.2f, 0.2f, 1.0f}, 0.0f};
    ui::draw_glyph(bench, fonts.get(), letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style, &cached_a);
    const std::size_t verts_per_glyph = bench.vertices().size();
    const std::int64_t t0 = p::monotonic_ns();
    for (int i = 0; i < 1000; ++i) {
        bench.clear();
        ui::draw_glyph(bench, fonts.get(), letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style, &cached_a);
    }
    const double us_per_1000 = static_cast<double>(p::monotonic_ns() - t0) / 1000.0;
    std::printf("    paint_cost: %.1f us per 1000 glyphs (%.2f us/glyph, %zu verts/glyph)\n",
                us_per_1000, us_per_1000 / 1000.0, verts_per_glyph);
    JAGE_CHECK(verts_per_glyph >= 8 && verts_per_glyph <= 80);
}

JAGE_TEST(input_glyph, a_composite_shows_two_glyphs_with_a_separator) {
    p::pin_device_class(p::DeviceClass::KeyboardMouse);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document single_doc, comp_doc;
    JAGE_CHECK(single_doc.load_markup("<UI><VisualElement style=\"flex-direction: row; align-items: flex-start\"><InputGlyph name=\"g\" glyph=\"key/w\"/></VisualElement></UI>"));
    JAGE_CHECK(comp_doc.load_markup("<UI><VisualElement style=\"flex-direction: row; align-items: flex-start\"><InputGlyph name=\"g\" glyph=\"key/s key/w\" separator=\"/\"/></VisualElement></UI>"));
    single_doc.set_measure(painter.measure());
    comp_doc.set_measure(painter.measure());
    single_doc.set_size(400, 100);
    comp_doc.set_size(400, 100);
    (void)single_doc.update();
    (void)comp_doc.update();
    fonts->settle();
    JAGE_CHECK(comp_doc.find("g")->box().world.width > single_doc.find("g")->box().world.width * 2.0f);

    ui::DrawList dl_single, dl_comp;
    painter.paint(single_doc, dl_single);
    painter.paint(comp_doc, dl_comp);
    JAGE_CHECK(dl_comp.vertices().size() > dl_single.vertices().size() * 2);

    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(evs);
}

JAGE_TEST(input_glyph, a_touch_class_hides_an_empty_glyph) {
    p::pin_device_class(p::DeviceClass::Touch);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><VisualElement style=\"flex-direction: row; align-items: flex-start\"><InputGlyph name=\"g\" glyph-keyboard=\"key/e\" glyph-gamepad=\"pad/south\" glyph-touch=\"\"/></VisualElement></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(400, 100);
    (void)doc.update();
    JAGE_CHECK(doc.find("g")->box().world.width == 0.0f && doc.find("g")->box().world.height == 0.0f);
    ui::DrawList dl;
    painter.paint(doc, dl);
    JAGE_CHECK(dl.vertices().empty());

    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(evs);
}

JAGE_TEST(input_glyph, a_layout_change_relabels_key_caps) {
    p::pin_device_class(p::DeviceClass::KeyboardMouse);
    std::vector<p::Event> evs;
    (void)p::poll_events(evs);

    ui::set_key_label_provider(p::backend::english_key_label);
    const ui::GlyphSet& km = ui::builtin_glyph_set("keyboard-mouse");
    JAGE_CHECK(km.text(ui::key_glyph(p::Key::Y)) == "Y");

    auto fonts = make_test_fonts();
    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><InputGlyph name=\"g\" glyph-keyboard=\"key/y\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(200, 80);
    (void)doc.update();
    fonts->settle();
    ui::DrawList dl_us;
    painter.paint(doc, dl_us);

    ui::set_key_label_provider(alt_key_label);
    p::backend::note_keyboard_layout_changed();
    (void)p::poll_events(evs);
    JAGE_CHECK(doc.update());
    fonts->settle();
    JAGE_CHECK(km.text(ui::key_glyph(p::Key::Y)) == "Z");
    ui::DrawList dl_alt;
    painter.paint(doc, dl_alt);
    JAGE_CHECK(draw_lists_differ(dl_us, dl_alt));

    ui::set_key_label_provider(nullptr);
    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(evs);
}

JAGE_TEST(input_glyph, element_side_table_reuses_slots) {
    ui::Document doc;
    doc.set_size(200, 100);
    for (int i = 0; i < 10'000; ++i) {
        ui::Element& g = doc.root().add(ui::make_element("InputGlyph"));
        g.set_attribute("glyph", "key/e");
        (void)doc.root().remove(&g);
    }
    JAGE_CHECK(doc.glyph_slot_capacity() <= 4);
}

JAGE_TEST(input_glyph, wall_clock_late_font_face_builds_and_paints_glyph_label_when_face_arrives) {
    const bool jobs_were_on = jage::jobs::started();
    if (!jobs_were_on) jage::jobs::start(2);
    auto fonts = std::make_shared<ui::FontSet>();
    fonts->set_clock(ui::GlyphClock::Wall);
    const std::string path = std::string(JAGE_UI_CHROME_FONTS) + "/" + std::string(ui::kChromeLatinFont);
    const std::size_t added = fonts->add_file("Roboto", path, 32.0f);
    JAGE_CHECK(added != static_cast<std::size_t>(-1));

    ui::Painter painter(fonts);
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><InputGlyph name=\"g\" glyph=\"pad/south\" device-class=\"gamepad-letters\"/></UI>"));
    doc.set_measure(painter.measure());
    doc.set_size(200, 80);
    (void)doc.update();

    // Before the deferred face finishes reading on a background job, only the vector shape draws (no text quads).
    ui::DrawList dl_before;
    painter.paint(doc, dl_before);
    const std::size_t verts_before = dl_before.vertices().size();
    JAGE_CHECK(verts_before > 0);

    // Let the background job read the face and place its glyph, then paint without touching device_epoch or attributes.
    fonts->settle();
    ui::DrawList dl_mid;
    painter.paint(doc, dl_mid);
    fonts->settle();
    ui::DrawList dl_after;
    painter.paint(doc, dl_after);
    JAGE_CHECK(dl_after.vertices().size() > verts_before);

    if (!jobs_were_on) jage::jobs::stop();
}

JAGE_TEST(input_glyph, draw_glyph_six_arg_allocates_zero_once_warm) {
    auto fonts = make_test_fonts();
    const ui::GlyphSet& letters = ui::builtin_glyph_set("letters");
    const ui::GlyphStyle style{ui::Color{1, 1, 1, 1}, ui::Color{0.2f, 0.2f, 0.2f, 1.0f}, 0.0f};
    ui::DrawList dl;
    dl.clear();
    // warm up both the DrawList capacity and the shaped label cache
    ui::draw_glyph(dl, *fonts, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
    fonts->settle();
    dl.clear();
    ui::draw_glyph(dl, *fonts, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);

    ui::reset_input_glyph_stats();
    jage::test_alloc::start();
    for (int i = 0; i < 200; ++i) {
        dl.clear();
        ui::draw_glyph(dl, *fonts, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
    }
    const jage::test_alloc::Allocations allocs = jage::test_alloc::stop();
    const ui::InputGlyphStats st = ui::input_glyph_stats();
    std::printf("    draw_glyph_six_arg_allocates_zero_once_warm: %llu allocs (%llu B), %llu builds across 200 warm calls\n",
                static_cast<unsigned long long>(allocs.thread_count), static_cast<unsigned long long>(allocs.thread_bytes),
                static_cast<unsigned long long>(st.label_builds));
    JAGE_CHECK(st.label_builds == 0);
    if (jage::test_alloc::counts()) JAGE_CHECK(allocs.thread_count == 0);
}

JAGE_TEST(input_glyph, draw_glyph_rebuilds_for_new_font_set_at_same_address) {
    const ui::GlyphSet& letters = ui::builtin_glyph_set("letters");
    const ui::GlyphStyle style{ui::Color{1, 1, 1, 1}, ui::Color{0.2f, 0.2f, 0.2f, 1.0f}, 0.0f};
    alignas(ui::FontSet) unsigned char storage[sizeof(ui::FontSet)];
    auto load_into = [](ui::FontSet& fs) {
        std::string err;
        (void)ui::load_default_fonts(fs, err, JAGE_UI_CHROME_FONTS);
        if (fs.count() == 0) {
            std::vector<std::uint8_t> bytes;
            const std::string path = std::string(JAGE_UI_CHROME_FONTS) + "/" + std::string(ui::kChromeLatinFont);
            if (p::read_file(path, bytes)) (void)ui::load_font_face(fs, "Roboto", bytes, {}, 32.0f, err);
        }
    };

    auto* f1 = new (storage) ui::FontSet();
    load_into(*f1);
    JAGE_CHECK(f1->count() > 0);
    const std::uint64_t serial1 = f1->serial();
    ui::Document doc;
    JAGE_CHECK(doc.load_markup("<UI><InputGlyph name=\"g\" glyph=\"pad/south\" device-class=\"gamepad-letters\"/></UI>"));
    doc.set_size(200, 100);
    ui::DrawList dl1;
    {
        ui::Painter painter1(std::shared_ptr<ui::FontSet>(std::shared_ptr<ui::FontSet>{}, f1));
        doc.set_measure(painter1.measure());
        (void)doc.update();
        ui::draw_glyph(dl1, *f1, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
        painter1.paint(doc, dl1);
        f1->settle();
        dl1.clear();
        ui::draw_glyph(dl1, *f1, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
        painter1.paint(doc, dl1);
    }
    doc.set_measure({});
    f1->~FontSet();

    auto* f2 = new (storage) ui::FontSet();
    JAGE_CHECK(static_cast<const void*>(f2) == static_cast<const void*>(storage));
    load_into(*f2);
    JAGE_CHECK(f2->count() > 0);
    const std::uint64_t serial2 = f2->serial();
    JAGE_CHECK(serial2 != serial1);
    ui::DrawList dl2;
    ui::DrawList dl_doc;
    {
        ui::Painter painter2(std::shared_ptr<ui::FontSet>(std::shared_ptr<ui::FontSet>{}, f2));
        doc.set_measure(painter2.measure());
        (void)doc.update();
        ui::draw_glyph(dl2, *f2, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
        painter2.paint(doc, dl_doc);
        f2->settle();
        dl2.clear();
        dl_doc.clear();
        ui::draw_glyph(dl2, *f2, letters, ui::GlyphId::PadSouth, ui::Rect{0, 0, 32, 32}, style);
        painter2.paint(doc, dl_doc);
    }
    doc.set_measure({});

    auto batch_serial = [](const ui::DrawList& dl, bool& found) {
        std::uint64_t s = 0;
        found = false;
        for (const ui::DrawBatch& b : dl.batches()) {
            if (b.texture != 0) {
                found = true;
                s = (b.texture & (1ull << 63)) != 0 ? ((b.texture >> 32) & 0xFFFFFFull) : ((b.texture >> 40) & 0xFFFFFFull);
            }
        }
        return s;
    };
    bool has_text_batch = false;
    const std::uint64_t seen_serial = batch_serial(dl2, has_text_batch);
    bool has_doc_batch = false;
    const std::uint64_t doc_serial = batch_serial(dl_doc, has_doc_batch);
    f2->~FontSet();
    std::printf("    same-address FontSet: serial1=%llu serial2=%llu draw_serial=%llu doc_serial=%llu\n",
                static_cast<unsigned long long>(serial1 & 0xFFFFFFull),
                static_cast<unsigned long long>(serial2 & 0xFFFFFFull),
                static_cast<unsigned long long>(seen_serial),
                static_cast<unsigned long long>(doc_serial));
    JAGE_CHECK(has_text_batch && seen_serial == (serial2 & 0xFFFFFFull));
    JAGE_CHECK(has_doc_batch && doc_serial == (serial2 & 0xFFFFFFull));
}

JAGE_TEST(input_glyph, measure_honours_definite_and_stretched_height_and_separator_centers_on_ink) {
    auto fonts = make_test_fonts();
    JAGE_CHECK(fonts->count() > 0);
    ui::Painter painter(fonts);
    ui::Document doc;
    const bool ok = doc.load_markup(
        "<UI><VisualElement style=\"flex-direction: column; width: 400px; height: 300px;\">"
        "<VisualElement style=\"flex-direction: row; height: 48px; align-items: stretch;\">"
        "<InputGlyph name=\"stretched\" device-class=\"gamepad-letters\" glyph=\"pad/south\"/>"
        "</VisualElement>"
        "<VisualElement style=\"flex-direction: row; height: 80px; align-items: center;\">"
        "<InputGlyph name=\"pct\" style=\"height: 50%;\" device-class=\"gamepad-letters\" glyph=\"pad/south\"/>"
        "<InputGlyph name=\"auto_g\" device-class=\"gamepad-letters\" glyph=\"pad/south\"/>"
        "</VisualElement>"
        "<VisualElement style=\"flex-direction: column; height: 80px; align-items: flex-start;\">"
        "<InputGlyph name=\"col_pct\" style=\"height: 50%;\" device-class=\"gamepad-letters\" glyph=\"pad/south\"/>"
        "</VisualElement>"
        "<InputGlyph name=\"comp\" style=\"height: 36px;\" device-class=\"keyboard-mouse\" glyph=\"key/a key/d\" separator=\"+\"/>"
        "</VisualElement></UI>");
    JAGE_CHECK(ok);
    doc.set_measure(painter.measure());
    doc.set_size(400.0f, 300.0f);
    (void)doc.update();

    const ui::Element* stretched = doc.find("stretched");
    const ui::Element* pct = doc.find("pct");
    const ui::Element* auto_g = doc.find("auto_g");
    const ui::Element* col_pct = doc.find("col_pct");
    const ui::Element* comp = doc.find("comp");
    JAGE_CHECK(stretched != nullptr && pct != nullptr && auto_g != nullptr && col_pct != nullptr && comp != nullptr);

    std::printf("    sizes: stretched=%.1fx%.1f pct=%.1fx%.1f auto=%.1fx%.1f col_pct=%.1fx%.1f\n",
                static_cast<double>(stretched->box().world.width), static_cast<double>(stretched->box().world.height),
                static_cast<double>(pct->box().world.width), static_cast<double>(pct->box().world.height),
                static_cast<double>(auto_g->box().world.width), static_cast<double>(auto_g->box().world.height),
                static_cast<double>(col_pct->box().world.width), static_cast<double>(col_pct->box().world.height));
    JAGE_CHECK(std::fabs(stretched->box().world.height - 48.0f) < 0.5f && std::fabs(stretched->box().world.width - 48.0f) < 0.5f);
    JAGE_CHECK(std::fabs(pct->box().world.height - 40.0f) < 0.5f && std::fabs(pct->box().world.width - 40.0f) < 0.5f);
    JAGE_CHECK(std::fabs(auto_g->box().world.height - 20.0f) < 0.5f && std::fabs(auto_g->box().world.width - 20.0f) < 0.5f);
    JAGE_CHECK(std::fabs(col_pct->box().world.height - 40.0f) < 0.5f && std::fabs(col_pct->box().world.width - 40.0f) < 0.5f);

    // Paint the composite InputGlyph alone and verify the "+" separator quad centers on its ink bounds.
    ui::DrawList dl;
    const ui::Rect cr{0.0f, 0.0f, comp->box().world.width, comp->box().world.height};
    doc.paint_input_glyph(*comp, dl, *fonts, cr);
    fonts->settle();
    dl.clear();
    doc.paint_input_glyph(*comp, dl, *fonts, cr);

    struct QuadBox { float min_x, max_x, min_y, max_y; };
    std::vector<QuadBox> quads;
    const auto& verts = dl.vertices();
    const auto& idxs = dl.indices();
    // The two keycaps share the letter page's batch with A, + and D.
    JAGE_CHECK(dl.draw_count() == 1 && dl.batches().front().untextured && dl.batches().front().texture != 0 && idxs.size() == 5 * 6);
    for (const ui::DrawBatch& b : dl.batches()) {
        for (std::uint32_t i = 0; i + 5 < b.index_count; i += 6) {
            if (verts[idxs[b.first_index + i]].mode != static_cast<std::uint32_t>(ui::DrawMode::Text)) continue;
            float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
            for (std::uint32_t k = 0; k < 6; ++k) {
                const ui::CanvasVertex& v = verts[idxs[b.first_index + i + k]];
                x0 = std::min(x0, v.x); x1 = std::max(x1, v.x);
                y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
            }
            quads.push_back(QuadBox{x0, x1, y0, y1});
        }
    }
    std::sort(quads.begin(), quads.end(), [](const QuadBox& a, const QuadBox& b) { return a.min_x < b.min_x; });
    std::printf("    composite text quads=%zu comp=%.1fx%.1f\n", quads.size(),
                static_cast<double>(cr.width), static_cast<double>(cr.height));
    JAGE_CHECK(quads.size() == 3);
    if (quads.size() == 3) {
        const float sep_cy = (quads[1].min_y + quads[1].max_y) * 0.5f;
        const float box_cy = cr.y + cr.height * 0.5f;
        std::printf("    separator ink_cy=%.2f box_cy=%.2f delta=%.2f\n",
                    static_cast<double>(sep_cy), static_cast<double>(box_cy), static_cast<double>(std::fabs(sep_cy - box_cy)));
        JAGE_CHECK(std::fabs(sep_cy - box_cy) < 0.5f);
    }
}
