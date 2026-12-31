#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/panel_settings.hpp"
#include "jage/ui/sounds.hpp"
#include "jage/ui/style.hpp"

namespace jage::audio { void hold_clip_worker_for_test(bool hold); }  // engine/audio/src/internal.hpp

namespace ui = jage::ui;
namespace au = jage::audio;
namespace p = jage::platform;

namespace {

au::ClipRef make_tone_clip(std::string_view name, float hz, float seconds = 0.08f, float amplitude = 0.5f) {
    jage::assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 1;
    const std::size_t count = static_cast<std::size_t>(static_cast<float>(pcm.sample_rate) * seconds);
    pcm.samples.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float phase = 6.2831853f * hz * static_cast<float>(i) / static_cast<float>(pcm.sample_rate);
        pcm.samples[i] = amplitude * std::sin(phase);
    }
    std::string error;
    return au::make_clip(pcm, au::ClipFormat::Float32, name, error);
}

std::vector<std::uint8_t> make_wav_bytes(float hz, float seconds = 0.08f, float amplitude = 0.5f) {
    constexpr std::uint32_t kRate = 48000;
    const std::uint32_t samples = static_cast<std::uint32_t>(static_cast<float>(kRate) * seconds);
    const std::uint32_t data_bytes = samples * 2u;
    const std::uint32_t riff_size = 36u + data_bytes;
    std::vector<std::uint8_t> out;
    out.reserve(44u + data_bytes);
    auto u16 = [&](std::uint16_t v) { out.push_back(static_cast<std::uint8_t>(v & 0xffu)); out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffu)); };
    auto u32 = [&](std::uint32_t v) { u16(static_cast<std::uint16_t>(v & 0xffffu)); u16(static_cast<std::uint16_t>((v >> 16) & 0xffffu)); };
    auto tag = [&](const char t[4]) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(t[i])); };
    tag("RIFF"); u32(riff_size); tag("WAVE");
    tag("fmt "); u32(16); u16(1); u16(1); u32(kRate); u32(kRate * 2u); u16(2); u16(16);
    tag("data"); u32(data_bytes);
    for (std::uint32_t i = 0; i < samples; ++i) {
        const float phase = 6.2831853f * hz * static_cast<float>(i) / static_cast<float>(kRate);
        const float s = std::clamp(amplitude * std::sin(phase), -1.0f, 1.0f);
        const std::int16_t q = static_cast<std::int16_t>(s * 32767.0f);
        u16(static_cast<std::uint16_t>(q));
    }
    return out;
}

bool start_offline(au::Engine& eng) {
    au::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    if (!eng.start(desc, error)) return false;
    eng.set_listener({});
    return true;
}

void flush_silence(au::Engine& eng) {
    eng.stop_all();
    eng.frame(1.0 / 60.0);
    eng.frame(1.0 / 60.0);
}

float render_rms(au::Engine& eng, int frames = 4) {
    std::vector<float> buf;
    std::uint32_t rate = 0, ch = 0;
    std::string error;
    JAGE_CHECK(eng.start_tap([&](std::span<const float> s) { buf.insert(buf.end(), s.begin(), s.end()); }, rate, ch, error));
    for (int i = 0; i < frames; ++i) eng.frame(1.0 / 60.0);
    eng.stop_tap();
    if (buf.empty()) return 0.0f;
    double sum = 0.0;
    for (const float s : buf) sum += static_cast<double>(s) * static_cast<double>(s);
    return static_cast<float>(std::sqrt(sum / static_cast<double>(buf.size())));
}

ui::PointerEvent click_at(const ui::Element& e, bool touch = false) {
    ui::PointerEvent ev;
    const ui::Rect r = e.box().world;
    ev.x = r.x + r.width * 0.5f;
    ev.y = r.y + r.height * 0.5f;
    ev.button = ui::PointerButton::Left;
    ev.touch = touch;
    return ev;
}

std::string css_url(const std::string& path) {
    std::string out;
    out.reserve(path.size() + 4);
    for (const char c : path) out.push_back(c == '\\' ? '/' : c);
    return out;
}

struct RecordedSound {
    ui::UiSoundEvent event = ui::UiSoundEvent::Focus;
    std::string element;
    std::string clip;
    std::string bus;
};

struct DiagnosticCapture {
    jage::core::DiagnosticSink prev_sink = nullptr;
    void* prev_user = nullptr;
    std::vector<std::string> warnings;
    DiagnosticCapture() {
        prev_sink = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink(&on_diag, this);
    }
    ~DiagnosticCapture() { jage::core::set_diagnostic_sink(prev_sink, prev_user); }
    static void on_diag(const jage::core::Diagnostic& d, void* user) {
        auto* self = static_cast<DiagnosticCapture*>(user);
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "ui") self->warnings.emplace_back(d.message);
        if (self->prev_sink != nullptr) self->prev_sink(d, self->prev_user);
    }
};


JAGE_TEST(sounds, number_field_plays_cancel_only_on_real_cancel_and_empty_list_click_is_silent) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ":root { sound-focus: ui/focus; sound-press: ui/press; sound-confirm: ui/ok; sound-cancel: ui/back; }",
        "num.uss"));
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<Button name=\"top\" style=\"width: 120px; height: 32px\"/>"
        "<NumberField name=\"qty\" value=\"5\" min=\"0\" max=\"100\" style=\"width: 120px; height: 32px\"/>"
        "<Button name=\"next\" style=\"width: 120px; height: 32px\"/>"
        "<ListView name=\"list\" style=\"width: 120px; height: 120px\">"
        "<Label name=\"row0\" class=\"jage-list__item\" text=\"A\" style=\"width: 120px; height: 24px\"/>"
        "</ListView>"
        "</UI>"));
    doc.set_size(640, 640);  // the number pad fits below its field and covers no control above it
    JAGE_CHECK(doc.update());

    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    ui::Element* top = doc.find("top");
    ui::Element* qty = doc.find("qty");
    ui::Element* next = doc.find("next");
    ui::Element* list = doc.find("list");
    JAGE_CHECK(top != nullptr && qty != nullptr && next != nullptr && list != nullptr);
    if (top == nullptr || qty == nullptr || next == nullptr || list == nullptr) return;

    // Down into NumberField and Down out to next Button plays Focus, Focus (never Cancel).
    doc.set_focus_visible(true);
    doc.focus(top);
    events.clear();
    ui::KeyEvent down;
    down.key = ui::Key::Down;
    (void)doc.key_down(down);
    JAGE_CHECK(doc.focused() == qty);
    (void)doc.key_down(down);
    JAGE_CHECK(doc.focused() == next);
    JAGE_CHECK(events.size() == 2 && events[0] == ui::UiSoundEvent::Focus && events[1] == ui::UiSoundEvent::Focus);

    // Clicking a Button while NumberField is focused plays Button Press and Confirm (never Cancel).
    doc.focus(qty);
    JAGE_CHECK(doc.update());
    events.clear();
    const ui::PointerEvent click_top = click_at(*top);
    doc.pointer_down(click_top);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Press);
    events.clear();
    doc.pointer_up(click_top);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);

    // Hiding a focused NumberField plays no Cancel.
    doc.focus(qty);
    events.clear();
    qty->set_inline_property("display", "none");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(events.empty());

    // Real cancels play Cancel (Escape, Navigation Cancel, pad cancel key) and Enter plays Confirm.
    qty->remove_inline_property("display");
    JAGE_CHECK(doc.update());
    doc.set_focus_visible(false);
    doc.focus(qty);
    events.clear();
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    (void)doc.key_down(esc);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);

    doc.focus(top);
    doc.focus(qty);
    events.clear();
    ui::NavigationEvent nav;
    nav.kind = ui::NavigationEvent::Kind::Cancel;
    nav.target = qty;
    JAGE_CHECK(doc.dispatch(nav));
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);

    doc.focus(top);
    doc.focus(qty);
    JAGE_CHECK(doc.update());
    ui::Element* pad_cancel = nullptr;
    doc.root().visit([&](ui::Element& el) {
        if (pad_cancel == nullptr && el.has_class("jage-number-pad__key") && el.attribute("data-key") == "cancel")
            pad_cancel = &el;
    });
    JAGE_CHECK(pad_cancel != nullptr);
    if (pad_cancel != nullptr) {
        events.clear();
        const ui::PointerEvent click_cancel = click_at(*pad_cancel);
        doc.pointer_down(click_cancel);
        events.clear();
        doc.pointer_up(click_cancel);
        JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);
    }

    doc.focus(top);
    doc.focus(qty);
    events.clear();
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    (void)doc.key_down(enter);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);

    // Removing an open NumberField plays no Cancel.
    doc.focus(top);
    doc.focus(qty);
    events.clear();
    JAGE_CHECK(doc.root().remove(qty));
    JAGE_CHECK(events.empty());

    // Clicking the empty part of a ListView plays neither Press nor Confirm.
    events.clear();
    const ui::Rect lb = list->box().world;
    ui::PointerEvent empty_list;
    empty_list.x = lb.x + lb.width * 0.5f;
    empty_list.y = lb.y + lb.height - 6.0f;
    doc.pointer_down(empty_list);
    doc.pointer_up(empty_list);
    JAGE_CHECK(events.empty());
}

}  // namespace

JAGE_TEST(sounds, sound_properties_are_known_and_inherited) {
    const std::vector<std::string_view> known = ui::known_properties();
    for (const std::string_view name : {"sound-focus", "sound-press", "sound-confirm", "sound-cancel", "sound-bus"}) {
        JAGE_CHECK(std::ranges::find(known, name) != known.end());
        JAGE_CHECK(ui::property_inherits(name));
    }
}

JAGE_TEST(sounds, inherited_sounds_share_one_pointer_across_subtrees) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(
        ":root { sound-focus: assets/audio/very_long_theme_focus_sound_name.wav; sound-confirm: assets/audio/very_long_theme_confirm_sound_name.wav; }\n"
        ".override { sound-confirm: assets/audio/custom_confirm_sound_name.wav; }\n",
        "shared.uss"));
    JAGE_CHECK(doc.load_markup(
        "<UI><VisualElement name=\"wrap\"><Button name=\"a\"/><Button name=\"b\" class=\"override\"/></VisualElement></UI>"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());
    const ui::Element* wrap = doc.find("wrap");
    const ui::Element* a = doc.find("a");
    const ui::Element* b = doc.find("b");
    JAGE_CHECK(wrap != nullptr && a != nullptr && b != nullptr);
    if (wrap == nullptr || a == nullptr || b == nullptr) return;
    JAGE_CHECK(doc.root().style().sounds.ptr != nullptr);
    JAGE_CHECK(wrap->style().sounds.ptr == doc.root().style().sounds.ptr);
    JAGE_CHECK(a->style().sounds.ptr == doc.root().style().sounds.ptr);
    JAGE_CHECK(b->style().sounds.ptr != doc.root().style().sounds.ptr);
    JAGE_CHECK(doc.sound_for(*b, ui::UiSoundEvent::Focus) == doc.sound_for(doc.root(), ui::UiSoundEvent::Focus));
    JAGE_CHECK(doc.sound_for(*b, ui::UiSoundEvent::Confirm) == "assets/audio/custom_confirm_sound_name.wav");
}

JAGE_TEST(sounds, stylesheet_and_theme_parse_inherit_var_and_silence) {
    ui::UiThemeFile theme;
    std::string error;
    const std::string json =
        "{\n"
        "  \"format\": \"jage-ui-theme\",\n"
        "  \"stylesheets\": [\"assets/ui/theme.uss\"],\n"
        "  \"sounds\": {\n"
        "    \"focus\": \"assets/audio/ui_focus.wav\",\n"
        "    \"press\": \"assets/audio/ui_press.wav\",\n"
        "    \"confirm\": \"assets/audio/ui_confirm.wav\",\n"
        "    \"cancel\": \"assets/audio/ui_cancel.wav\",\n"
        "    \"bus\": \"interface\"\n"
        "  }\n"
        "}\n";
    JAGE_CHECK(ui::read_ui_theme(json, theme, error));
    JAGE_CHECK(theme.stylesheets.size() == 1 && theme.stylesheets[0] == "assets/ui/theme.uss");
    JAGE_CHECK(theme.sounds.focus == "assets/audio/ui_focus.wav" && theme.sounds.press == "assets/audio/ui_press.wav");
    JAGE_CHECK(theme.sounds.confirm == "assets/audio/ui_confirm.wav" && theme.sounds.cancel == "assets/audio/ui_cancel.wav");
    JAGE_CHECK(theme.sounds.bus == "interface");

    ui::UiThemeFile bad;
    JAGE_CHECK(!ui::read_ui_theme("{\"format\": \"jage-ui-theme\", \"sounds\": {\"hover\": \"x.wav\"}}", bad, error));
    JAGE_CHECK(!error.empty());

    const std::string theme_uss = ui::theme_sounds_stylesheet(theme.sounds);
    JAGE_CHECK(!theme_uss.empty());

    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(theme_uss, "theme#sounds"));
    JAGE_CHECK(doc.add_stylesheet(
        ":root { --alt-confirm: \"ui/alt_confirm\"; }\n"
        ".alt { sound-confirm: var(--alt-confirm); }\n"
        ".quiet { sound-press: none; sound-confirm: none; }\n"
        ".custom-bus { sound-bus: \"menu-sfx\"; }\n",
        "override.uss"));
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<Button name=\"plain\" style=\"width: 80px; height: 30px\"/>"
        "<Button name=\"alt\" class=\"alt\" style=\"width: 80px; height: 30px\"/>"
        "<VisualElement class=\"quiet\"><Button name=\"silent\" style=\"width: 80px; height: 30px\"/></VisualElement>"
        "<Button name=\"busbtn\" class=\"custom-bus\" style=\"width: 80px; height: 30px\"/>"
        "</UI>"));
    doc.set_size(400, 200);
    JAGE_CHECK(doc.update() && doc.issues().empty());

    const ui::Element* plain = doc.find("plain");
    const ui::Element* alt = doc.find("alt");
    const ui::Element* silent = doc.find("silent");
    const ui::Element* busbtn = doc.find("busbtn");
    JAGE_CHECK(plain != nullptr && alt != nullptr && silent != nullptr && busbtn != nullptr);
    if (plain == nullptr || alt == nullptr || silent == nullptr || busbtn == nullptr) return;

    JAGE_CHECK(doc.sound_for(*plain, ui::UiSoundEvent::Focus) == "assets/audio/ui_focus.wav");
    JAGE_CHECK(doc.sound_for(*plain, ui::UiSoundEvent::Press) == "assets/audio/ui_press.wav");
    JAGE_CHECK(doc.sound_for(*plain, ui::UiSoundEvent::Confirm) == "assets/audio/ui_confirm.wav");
    JAGE_CHECK(doc.sound_for(*plain, ui::UiSoundEvent::Cancel) == "assets/audio/ui_cancel.wav");
    JAGE_CHECK(doc.sound_bus_for(*plain) == "interface");
    JAGE_CHECK(doc.sound_for(*alt, ui::UiSoundEvent::Confirm) == "ui/alt_confirm");
    JAGE_CHECK(doc.sound_for(*silent, ui::UiSoundEvent::Press).empty());
    JAGE_CHECK(doc.sound_for(*silent, ui::UiSoundEvent::Confirm).empty());
    JAGE_CHECK(doc.sound_declared(*silent, ui::UiSoundEvent::Confirm));
    JAGE_CHECK(doc.sound_for(*silent, ui::UiSoundEvent::Focus) == "assets/audio/ui_focus.wav");
    JAGE_CHECK(doc.sound_bus_for(*busbtn) == "menu-sfx");
    doc.root().set_inline_property("sound-confirm", "assets/audio/dynamic.wav");
    JAGE_CHECK(doc.update());
    JAGE_CHECK(doc.sound_for(*plain, ui::UiSoundEvent::Confirm) == "assets/audio/dynamic.wav");
}

JAGE_TEST(sounds, missing_clip_is_named_in_warning_and_reported_once) {
    ui::clear_ui_sound_cache();
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    DiagnosticCapture cap;
    ui::UiSoundStats stats;
    const auto v1 = ui::play_ui_sound("ui/missing_clip_xyz.wav", {}, &stats, &eng);
    const auto v2 = ui::play_ui_sound("ui/missing_clip_xyz.wav", {}, &stats, &eng);
    JAGE_CHECK(!v1.valid() && !v2.valid());
    JAGE_CHECK(stats.missing == 2);
    JAGE_CHECK(cap.warnings.size() == 1);
    if (!cap.warnings.empty()) {
        JAGE_CHECK(cap.warnings[0].find("ui/missing_clip_xyz.wav") != std::string::npos);
        JAGE_CHECK(cap.warnings[0].find("std::string") == std::string::npos);
    }
    eng.stop();
    ui::clear_ui_sound_cache();
}

JAGE_TEST(sounds, default_bus_stays_interface_even_when_ui_bus_exists) {
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    au::BusDesc ui_bus;
    ui_bus.id = "ui";
    JAGE_CHECK(eng.define_bus(ui_bus) < au::kMaxBuses);
    JAGE_CHECK(ui::resolve_ui_sound_bus(eng, "") == "interface");
    JAGE_CHECK(eng.find_bus("interface") < au::kMaxBuses);
    JAGE_CHECK(ui::resolve_ui_sound_bus(eng, "ui") == "ui");
    eng.stop();
}

JAGE_TEST(sounds, stylesheet_prewarms_sound_clips_before_first_press) {
    ui::clear_ui_sound_cache();
    const jage::test::TempDir dir("ui-sound-prewarm");
    const std::string press_wav = p::join(dir.path(), "prewarm_press.wav");
    // a project of its own: its derivation cache is empty in every run
    JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), "{}\n") && p::write_file(press_wav, make_wav_bytes(520.0f)));

    au::Engine eng;
    JAGE_CHECK(start_offline(eng));

    ui::Document doc;
    doc.set_sound_engine(&eng);
    JAGE_CHECK(doc.add_stylesheet(":root { sound-press: url(\"" + css_url(press_wav) + "\"); }", "prewarm.uss"));
    JAGE_CHECK(doc.load_markup("<UI><Button name=\"go\" style=\"width: 100px; height: 32px\"/></UI>"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());

    const ui::Element* go = doc.find("go");
    JAGE_CHECK(go != nullptr);
    if (go != nullptr) {
        doc.pointer_down(click_at(*go));
        JAGE_CHECK(doc.sound_stats().played == 1);
        JAGE_CHECK(doc.sound_stats().cache_hits == 1 && doc.sound_stats().cache_misses == 0);
    }
    eng.stop();
    ui::clear_ui_sound_cache();
}

// Bug: a stylesheet's clips and the first play of any other were read and decoded on the thread that asked, a game's window thread.
JAGE_TEST(sounds, a_theme_clip_is_read_on_a_job_and_a_play_before_it_is_there_stays_silent) {
    ui::clear_ui_sound_cache();
    const jage::jobs::ScopedStart pool(4);
    std::atomic<int> on_caller{0}, on_jobs{0};
    std::atomic<bool> held{true};
    const au::ClipRef tone = make_tone_clip("tone", 520.0f);
    ui::set_ui_sound_asset_resolver([&](std::string_view ref) {
        return ui::UiSoundLoad{[&, there = ref != "ui/none.wav"](std::string& error) -> au::ClipRef {
            const bool caller = jage::jobs::current_worker() == 0;
            ++(caller ? on_caller : on_jobs);
            while (held && !caller) p::sleep_ns(1'000'000);
            if (!there) error = "no such file";
            return there ? tone : nullptr;
        }};
    });
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    DiagnosticCapture cap;
    ui::Document doc;
    doc.set_sound_engine(&eng);
    // each way to add a sheet is back while the load still runs
    JAGE_CHECK(doc.add_stylesheet(":root { sound-press: \"ui/press.wav\"; }", "theme.uss"));
    JAGE_CHECK(doc.replace_stylesheet("theme.uss", ":root { sound-press: \"ui/press.wav\"; sound-confirm: \"ui/none.wav\"; }"));
    JAGE_CHECK(doc.load_markup("<UI><Button name=\"go\" style=\"width: 100px; height: 32px\"/></UI>"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());
    const ui::Element* go = doc.find("go");
    JAGE_CHECK(go != nullptr);
    if (go != nullptr) {
        doc.pointer_down(click_at(*go));
        JAGE_CHECK(doc.sound_stats().played == 0 && doc.sound_stats().cache_misses == 1 && doc.sound_stats().missing == 0);
        JAGE_CHECK(!ui::play_ui_sound("ui/late.wav", {}, nullptr, &eng).valid());
    }
    JAGE_CHECK(cap.warnings.empty() && on_caller == 0);
    held = false;
    // the pool ends the loads without this thread, as in a game: a waiting thread helps and would run some itself
    const jage::test::HangDeadline wait(60);
    while (on_jobs != 3 && wait.open()) p::sleep_ns(1'000'000);
    ui::wait_ui_sounds();
    if (go != nullptr) {
        doc.pointer_cancel(0);
        doc.pointer_down(click_at(*go));
        JAGE_CHECK(doc.sound_stats().played == 1 && doc.sound_stats().cache_hits == 1);
    }
    JAGE_CHECK(ui::play_ui_sound("ui/late.wav", {}, nullptr, &eng).valid());
    // a clip that did not load is named by the first play that wanted it
    JAGE_CHECK(cap.warnings.empty() && !ui::play_ui_sound("ui/none.wav", {}, nullptr, &eng).valid() && !ui::play_ui_sound("ui/none.wav", {}, nullptr, &eng).valid());
    JAGE_CHECK(cap.warnings.size() == 1 && cap.warnings[0].find("no such file") != std::string::npos);
    std::printf("    %d loads on jobs, %d on the caller\n", on_jobs.load(), on_caller.load());
    JAGE_CHECK(on_caller == 0 && on_jobs == 3);
    eng.stop();
    ui::set_ui_sound_asset_resolver({});
    ui::clear_ui_sound_cache();
}

// Bug: a load counted as ended while its clip still derived: the press was a hit nobody heard, a clip that did not derive was never named.
JAGE_TEST(sounds, a_theme_clip_that_still_derives_is_not_there_yet) {
    ui::clear_ui_sound_cache();
    const jage::jobs::ScopedStart pool(4);
    const jage::test::TempDir dir("ui-sound-derive");
    const std::string press_wav = p::join(dir.path(), "press.wav"), broken_flac = p::join(dir.path(), "broken.flac");
    // a header that reads, of a file without one whole frame
    std::vector<std::uint8_t> flac{'f', 'L', 'a', 'C', 0x80, 0, 0, 34, 0x10, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0x0B, 0xB8, 0, 0xF0, 0, 0, 0x10, 0};
    flac.resize(50);
    JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), "{}\n") && p::write_file(press_wav, make_wav_bytes(520.0f)) && p::write_file(broken_flac, flac));
    std::atomic<int> read{0};
    ui::set_ui_sound_asset_resolver([&](std::string_view ref) {
        return ui::UiSoundLoad{[&, file = std::string(ref)](std::string& error) {
            au::ClipRef clip = au::load_clip_file(file, au::ClipPolicy{}, error);
            ++read;
            return clip;
        }};
    });
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    DiagnosticCapture cap;
    ui::Document doc;
    doc.set_sound_engine(&eng);
    au::hold_clip_worker_for_test(true);
    JAGE_CHECK(doc.add_stylesheet(":root { sound-press: url(\"" + css_url(press_wav) + "\"); sound-cancel: url(\"" + css_url(broken_flac) + "\"); }", "theme.uss"));
    JAGE_CHECK(doc.load_markup("<UI><Button name=\"go\" style=\"width: 100px; height: 32px\"/></UI>"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());
    const jage::test::HangDeadline wait(60);
    while (read != 2 && wait.open()) p::sleep_ns(1'000'000);
    const ui::Element* go = doc.find("go");
    JAGE_CHECK(go != nullptr && read == 2);
    if (go != nullptr) {
        doc.pointer_down(click_at(*go));
        JAGE_CHECK(doc.sound_stats().played == 0 && doc.sound_stats().cache_misses == 1 && doc.sound_stats().cache_hits == 0);
        doc.pointer_cancel(0);
    }
    (void)ui::play_ui_sound(css_url(broken_flac), {}, nullptr, &eng);
    JAGE_CHECK(cap.warnings.empty());
    au::hold_clip_worker_for_test(false);
    ui::wait_ui_sounds();
    if (go != nullptr) {
        doc.pointer_down(click_at(*go));
        JAGE_CHECK(doc.sound_stats().played == 1 && doc.sound_stats().cache_hits == 1 && doc.sound_stats().cache_misses == 1);
        JAGE_CHECK(render_rms(eng) > 0.05f);
    }
    ui::UiSoundStats stats;
    JAGE_CHECK(!ui::play_ui_sound(css_url(broken_flac), {}, &stats, &eng).valid() && !ui::play_ui_sound(css_url(broken_flac), {}, &stats, &eng).valid());
    JAGE_CHECK(stats.missing == 2 && cap.warnings.size() == 1 && cap.warnings[0].find("broken.flac") != std::string::npos);
    eng.stop();
    ui::set_ui_sound_asset_resolver({});
    ui::clear_ui_sound_cache();
}

JAGE_TEST(sounds, all_four_events_route_to_ui_bus_and_follow_volume_mute_and_pause) {
    ui::clear_ui_sound_cache();
    const jage::test::TempDir dir("ui-sounds");
    JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), "{}\n"));  // a derivation cache of its own
    const std::string focus_wav = p::join(dir.path(), "focus.wav");
    const std::string press_wav = p::join(dir.path(), "press.wav");
    const std::string confirm_wav = p::join(dir.path(), "confirm.wav");
    const std::string cancel_wav = p::join(dir.path(), "cancel.wav");
    JAGE_CHECK(p::write_file(focus_wav, make_wav_bytes(440.0f)));
    JAGE_CHECK(p::write_file(press_wav, make_wav_bytes(550.0f)));
    JAGE_CHECK(p::write_file(confirm_wav, make_wav_bytes(660.0f)));
    JAGE_CHECK(p::write_file(cancel_wav, make_wav_bytes(330.0f)));

    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    au::BusDesc ui_bus;
    ui_bus.id = "interface";
    const au::BusId iface_bus = eng.define_bus(ui_bus);
    JAGE_CHECK(iface_bus < au::kMaxBuses);

    ui::Document doc;
    doc.set_sound_engine(&eng);
    const std::string uss =
        ":root {\n"
        "  sound-focus: url(\"" + css_url(focus_wav) + "\");\n"
        "  sound-press: url(\"" + css_url(press_wav) + "\");\n"
        "  sound-confirm: url(\"" + css_url(confirm_wav) + "\");\n"
        "  sound-cancel: url(\"" + css_url(cancel_wav) + "\");\n"
        "}\n"
        ".muted { sound-confirm: none; sound-press: none; }\n";
    JAGE_CHECK(doc.add_stylesheet(uss, "theme.uss"));
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<Button name=\"ok\" style=\"width: 100px; height: 32px\"/>"
        "<Button name=\"back\" data-cancel=\"true\" style=\"width: 100px; height: 32px\"/>"
        "<Button name=\"quiet\" class=\"muted\" style=\"width: 100px; height: 32px\"/>"
        "<Button name=\"off\" enabled=\"false\" style=\"width: 100px; height: 32px\"/>"
        "</UI>"));
    doc.set_size(400, 300);
    JAGE_CHECK(doc.update());

    std::vector<RecordedSound> seen;
    doc.on_sound = [&](const ui::Element& el, ui::UiSoundEvent ev, std::string_view clip, std::string_view bus) {
        seen.push_back(RecordedSound{ev, std::string(el.name()), std::string(clip), std::string(bus)});
    };

    ui::Element* ok = doc.find("ok");
    ui::Element* back = doc.find("back");
    ui::Element* quiet = doc.find("quiet");
    ui::Element* off = doc.find("off");
    JAGE_CHECK(ok != nullptr && back != nullptr && quiet != nullptr && off != nullptr);
    if (ok == nullptr || back == nullptr || quiet == nullptr || off == nullptr) { eng.stop(); return; }

    doc.set_focus_visible(true);
    doc.focus(ok);
    const float rms_focus = render_rms(eng);
    JAGE_CHECK(seen.size() == 1 && seen[0].event == ui::UiSoundEvent::Focus && seen[0].bus == "interface" && rms_focus > 0.05f);

    flush_silence(eng);
    doc.pointer_down(click_at(*ok));
    const float rms_press = render_rms(eng);
    JAGE_CHECK(seen.size() == 2 && seen[1].event == ui::UiSoundEvent::Press && rms_press > 0.05f);

    flush_silence(eng);
    doc.pointer_up(click_at(*ok));
    const float rms_confirm = render_rms(eng);
    JAGE_CHECK(seen.size() == 3 && seen[2].event == ui::UiSoundEvent::Confirm && rms_confirm > 0.05f);

    flush_silence(eng);
    doc.pointer_down(click_at(*back));
    doc.pointer_up(click_at(*back));
    const float rms_cancel = render_rms(eng);
    JAGE_CHECK(seen.size() == 5 && seen[3].event == ui::UiSoundEvent::Press && seen[4].event == ui::UiSoundEvent::Cancel && rms_cancel > 0.05f);

    // Bus volume scaling, mute and ignore_pause on the interface bus
    flush_silence(eng);
    eng.set_paused(true);
    eng.set_bus_volume(iface_bus, 0.25f);
    for (int i = 0; i < 2; ++i) eng.frame(1.0 / 60.0);  // a new volume starts with the next frame and ramps over it
    (void)doc.trigger_sound(*ok, ui::UiSoundEvent::Confirm);
    const float rms_quarter = render_rms(eng);
    JAGE_CHECK(rms_confirm > 0.05f && std::fabs(rms_quarter / rms_confirm - 0.25f) < 0.01f);

    flush_silence(eng);
    eng.set_bus_mute(iface_bus, true);
    (void)doc.trigger_sound(*ok, ui::UiSoundEvent::Confirm);
    const float rms_muted = render_rms(eng);
    JAGE_CHECK(rms_muted < 1e-4f);
    eng.set_bus_mute(iface_bus, false);
    eng.set_bus_volume(iface_bus, 1.0f);
    eng.set_paused(false);

    // none silencing and disabled controls play nothing
    const std::size_t before_silent = seen.size();
    doc.pointer_down(click_at(*quiet));
    doc.pointer_up(click_at(*quiet));
    doc.pointer_down(click_at(*off));
    doc.pointer_up(click_at(*off));
    JAGE_CHECK(seen.size() == before_silent);

    // Custom sound-bus routes to that bus independently of interface
    au::BusDesc custom_bus;
    custom_bus.id = "menu_fx";
    const au::BusId custom_bus_id = eng.define_bus(custom_bus);
    JAGE_CHECK(custom_bus_id < au::kMaxBuses);
    eng.set_bus_mute(iface_bus, true);
    eng.set_bus_volume(custom_bus_id, 1.0f);
    ok->set_inline_property("sound-bus", "menu_fx");
    JAGE_CHECK(doc.update());
    flush_silence(eng);
    (void)doc.trigger_sound(*ok, ui::UiSoundEvent::Confirm);
    const float rms_custom = render_rms(eng);
    JAGE_CHECK(rms_custom > 0.05f);

    eng.stop();
    ui::clear_ui_sound_cache();
}

// Document::rebuild restoring focus does not replay Focus.
JAGE_TEST(sounds, rebuild_restoring_focus_plays_no_focus_sound) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; }", "rebuild.uss"));
    JAGE_CHECK(doc.load_markup("<UI><VisualElement name=\"box\"><Button name=\"a\" style=\"width: 80px; height: 28px\"/></VisualElement></UI>"));
    doc.set_size(200, 100);
    JAGE_CHECK(doc.update());
    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    doc.set_focus_visible(true);
    doc.focus(doc.find("a"));
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Focus);

    events.clear();
    ui::Element* box = doc.find("box");
    JAGE_CHECK(box != nullptr);
    if (box != nullptr) {
        doc.rebuild(*box, [](ui::Element& parent) {
            ui::Element& btn = parent.add(ui::make_element("Button"));
            btn.set_name("a");
            btn.set_inline_style("width: 80px; height: 28px");
        });
    }
    JAGE_CHECK(doc.focused() != nullptr && doc.focused()->name() == "a");
    JAGE_CHECK(events.empty());
}

// tapping a TextField plays neither Press nor Confirm.
JAGE_TEST(sounds, clicking_a_text_field_plays_neither_press_nor_confirm) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; sound-press: ui/press; sound-confirm: ui/confirm; sound-cancel: ui/cancel; }", "tf.uss"));
    JAGE_CHECK(doc.load_markup("<UI><TextField name=\"tf\" style=\"width: 140px; height: 28px\"/></UI>"));
    doc.set_size(300, 120);
    JAGE_CHECK(doc.update());
    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    const ui::Element* tf = doc.find("tf");
    JAGE_CHECK(tf != nullptr);
    if (tf != nullptr) {
        doc.pointer_down(click_at(*tf));
        doc.pointer_up(click_at(*tf));
    }
    JAGE_CHECK(doc.focused() == tf);
    JAGE_CHECK(events.empty());
}

// Enter in a TextField plays Confirm once even when a submit handler stops navigation.
JAGE_TEST(sounds, textfield_enter_plays_confirm_once_even_when_submit_handler_stops_event) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-confirm: ui/confirm; sound-cancel: ui/cancel; }", "tf-enter.uss"));
    JAGE_CHECK(doc.load_markup("<UI><TextField name=\"tf\" style=\"width: 140px; height: 28px\"/></UI>"));
    doc.set_size(300, 120);
    JAGE_CHECK(doc.update());
    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    ui::Element* tf = doc.find("tf");
    JAGE_CHECK(tf != nullptr);
    if (tf == nullptr) return;
    bool stopped = false;
    tf->on_navigation = [&](ui::Element&, ui::NavigationEvent& n) {
        if (n.kind == ui::NavigationEvent::Kind::Submit) { stopped = true; n.stopped = true; }
    };
    doc.focus(tf);
    events.clear();
    ui::KeyEvent enter;
    enter.key = ui::Key::Enter;
    (void)doc.key_down(enter);
    JAGE_CHECK(stopped);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);

    events.clear();
    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    (void)doc.key_down(esc);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);
}

// Bug: only a sheet's own clips were loaded ahead: a sound-press in a style attribute, set by code or through var() was silent at its first press.
JAGE_TEST(sounds, an_inline_or_var_clip_loads_when_its_element_is_styled) {
    ui::clear_ui_sound_cache();
    std::vector<std::string> loaded;
    const au::ClipRef tone = make_tone_clip("tone", 480.0f);
    ui::set_ui_sound_asset_resolver([&](std::string_view ref) {
        return ui::UiSoundLoad{[&, name = std::string(ref)](std::string&) { loaded.push_back(name); return tone; }};
    });
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));
    ui::Document doc;
    doc.set_sound_engine(&eng);
    JAGE_CHECK(doc.add_stylesheet(":root { --click: ui/var.wav; } #second { sound-press: var(--click); }", "theme.uss"));
    JAGE_CHECK(doc.load_markup("<UI><Button name=\"first\" style=\"width: 100px; height: 32px; sound-press: ui/inline.wav\"/><Button name=\"second\" style=\"width: 100px; height: 32px\"/></UI>"));
    doc.set_size(200, 200);
    JAGE_CHECK(doc.update() && loaded == (std::vector<std::string>{"ui/inline.wav", "ui/var.wav"}));
    ui::Element* second = doc.find("second");
    JAGE_CHECK(second != nullptr);
    if (second == nullptr) return;
    second->set_inline_property("sound-press", "ui/code.wav");
    JAGE_CHECK(doc.update() && loaded.size() == 3 && loaded.back() == "ui/code.wav");
    doc.pointer_down(click_at(*second));
    JAGE_CHECK(doc.sound_stats().played == 1 && doc.sound_stats().cache_hits == 1 && doc.sound_stats().cache_misses == 0);
    eng.stop();
    ui::set_ui_sound_asset_resolver({});
    ui::clear_ui_sound_cache();
}

// Bug: the text a platform's own keyboard hands in confirmed the field without its sound; a number it refuses confirms nothing.
JAGE_TEST(sounds, text_from_an_external_keyboard_plays_confirm_once) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-confirm: ui/confirm; }", "external.uss"));
    JAGE_CHECK(doc.load_markup("<UI><TextField name=\"tf\" style=\"width: 140px; height: 28px\"/><NumberField name=\"n\" low=\"0\" high=\"10\" style=\"width: 140px; height: 28px\"/></UI>"));
    doc.set_size(300, 200);
    JAGE_CHECK(doc.update());
    std::vector<std::string> confirmed;
    doc.on_sound = [&](const ui::Element& e, ui::UiSoundEvent ev, std::string_view, std::string_view) {
        if (ev == ui::UiSoundEvent::Confirm) confirmed.emplace_back(e.name());
    };
    ui::Element* tf = doc.find("tf");
    ui::Element* n = doc.find("n");
    JAGE_CHECK(tf != nullptr && n != nullptr);
    if (tf == nullptr || n == nullptr) return;
    JAGE_CHECK(doc.submit_text_entry(*tf, "Ada") && confirmed == std::vector<std::string>{"tf"});
    JAGE_CHECK(!doc.submit_text_entry(*n, "eleven") && confirmed.size() == 1);
    JAGE_CHECK(doc.submit_text_entry(*n, "7") && confirmed == (std::vector<std::string>{"tf", "n"}));
}

// Cancel plays only when a handler or control took it, never on an unhandled Esc or pad B over a HUD.
JAGE_TEST(sounds, cancel_plays_only_when_handled_never_over_unhandled_hud) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-cancel: ui/cancel; }", "hud.uss"));
    JAGE_CHECK(doc.load_markup("<UI><Label name=\"hp\" text=\"100\"/></UI>"));
    doc.set_size(300, 120);
    JAGE_CHECK(doc.update());
    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    ui::KeyEvent esc;
    esc.key = ui::Key::Escape;
    (void)doc.key_down(esc);
    (void)doc.cancel(doc.root());
    JAGE_CHECK(events.empty());

    doc.root().on_navigation = [](ui::Element&, ui::NavigationEvent& n) {
        if (n.kind == ui::NavigationEvent::Kind::Cancel) n.stopped = true;
    };
    (void)doc.key_down(esc);
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);
}

// one action plays at most one clip, and Focus plays only with focus_visible().
JAGE_TEST(sounds, one_action_plays_at_most_one_clip_and_focus_requires_focus_visible) {
    // press on an unfocused control plays Press only, not Focus + Press
    {
        ui::Document doc;
        doc.set_focus_visible(false);  // a pointer is in use: a new document shows its focus
        JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; sound-press: ui/press; sound-confirm: ui/confirm; }", "one.uss"));
        JAGE_CHECK(doc.load_markup("<UI><Button name=\"b1\" style=\"width: 80px; height: 28px\"/></UI>"));
        doc.set_size(200, 100);
        JAGE_CHECK(doc.update());
        std::vector<ui::UiSoundEvent> events;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

        ui::Element* b1 = doc.find("b1");
        JAGE_CHECK(b1 != nullptr);
        if (b1 != nullptr) {
            doc.focus(b1);
            JAGE_CHECK(events.empty());  // focus_visible() is false
            doc.focus(nullptr);
            doc.pointer_down(click_at(*b1));
            JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Press);
        }
    }
    // tab strip Tab plays Confirm only, not Focus + Confirm
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; sound-confirm: ui/confirm; }", "tabs.uss"));
        JAGE_CHECK(doc.load_markup(
            "<UI>"
            "<Button name=\"t1\" navigation=\"tab\" style=\"width: 80px; height: 28px\"/>"
            "<Button name=\"t2\" navigation=\"tab\" style=\"width: 80px; height: 28px\"/>"
            "</UI>"));
        doc.set_size(200, 100);
        JAGE_CHECK(doc.update());
        std::vector<ui::UiSoundEvent> events;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

        doc.focus(doc.find("t1"));
        events.clear();
        ui::KeyEvent tab;
        tab.key = ui::Key::Tab;
        (void)doc.key_down(tab);
        JAGE_CHECK(doc.focused() != nullptr && doc.focused()->name() == "t2");
        JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);
    }
    // a new document shows its focus: the default focus its first update places plays nothing
    {
        ui::Document doc;
        int heard = 0;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent, std::string_view, std::string_view) { ++heard; };
        JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; }", "first.uss"));
        JAGE_CHECK(doc.load_markup("<UI default-focus=\"b1\"><Button name=\"b1\" style=\"width: 80px; height: 28px\"/></UI>"));
        doc.set_size(200, 160);
        JAGE_CHECK(doc.update() && doc.focused() != nullptr && doc.focused() == doc.find("b1") && heard == 0);
    }
    // after a pointer was in use the first arrow with default-focus plays Focus once on the final element
    {
        ui::Document doc;
        doc.set_focus_visible(false);
        JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; }", "def.uss"));
        JAGE_CHECK(doc.load_markup(
            "<UI default-focus=\"b1\">"
            "<Button name=\"b1\" style=\"width: 80px; height: 28px\"/>"
            "<Button name=\"b2\" style=\"width: 80px; height: 28px\"/>"
            "</UI>"));
        doc.set_size(200, 160);
        JAGE_CHECK(doc.update());
        std::vector<RecordedSound> seen;
        doc.on_sound = [&](const ui::Element& el, ui::UiSoundEvent ev, std::string_view clip, std::string_view bus) {
            seen.push_back(RecordedSound{ev, std::string(el.name()), std::string(clip), std::string(bus)});
        };

        JAGE_CHECK(doc.focused() == nullptr);
        ui::KeyEvent down;
        down.key = ui::Key::Down;
        (void)doc.key_down(down);
        JAGE_CHECK(doc.focused() != nullptr && doc.focused()->name() == "b2");
        JAGE_CHECK(seen.size() == 1 && seen[0].event == ui::UiSoundEvent::Focus && seen[0].element == "b2");
    }
}

// controls stay audible when a change handler removes them, and keyboard/pad inputs sound alike.
JAGE_TEST(sounds, controls_stay_audible_when_handler_removes_element_and_on_keyboard_or_pad) {
    // Toggle whose change handler removes itself still plays Confirm
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(":root { sound-press: ui/press; sound-confirm: ui/confirm; }", "t.uss"));
        JAGE_CHECK(doc.load_markup("<UI><Toggle name=\"tog\" style=\"width: 100px; height: 28px\"/></UI>"));
        doc.set_size(200, 100);
        JAGE_CHECK(doc.update());
        std::vector<ui::UiSoundEvent> events;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

        ui::Element* tog = doc.find("tog");
        JAGE_CHECK(tog != nullptr);
        if (tog != nullptr) {
            tog->on_change = [&](ui::Element& self) { (void)doc.root().remove(&self); };
            const ui::PointerEvent ev = click_at(*tog);
            doc.pointer_down(ev);
            events.clear();
            doc.pointer_up(ev);
            JAGE_CHECK(doc.find("tog") == nullptr);
            JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);
        }
    }
    // ListView row (picked as the rows a list makes are) whose change handler removes the ListView still plays Confirm
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(":root { sound-confirm: ui/confirm; }", "l.uss"));
        JAGE_CHECK(doc.load_markup(
            "<UI><ListView name=\"lv\" style=\"width: 120px; height: 80px\">"
            "<Label name=\"r0\" class=\"jage-list__item\" picking=\"position\" text=\"A\" style=\"height: 24px\"/>"
            "<Label name=\"r1\" class=\"jage-list__item\" picking=\"position\" text=\"B\" style=\"height: 24px\"/>"
            "</ListView></UI>"));
        doc.set_size(200, 120);
        JAGE_CHECK(doc.update());
        std::vector<ui::UiSoundEvent> events;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

        ui::Element* lv = doc.find("lv");
        ui::Element* r1 = doc.find("r1");
        JAGE_CHECK(lv != nullptr && r1 != nullptr);
        if (lv != nullptr && r1 != nullptr) {
            lv->on_change = [&](ui::Element& self) { (void)doc.root().remove(&self); };
            const ui::PointerEvent ev = click_at(*r1);
            doc.pointer_down(ev);
            events.clear();
            doc.pointer_up(ev);
            JAGE_CHECK(doc.find("lv") == nullptr);
            JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);
        }
    }
    // Dropdown click opening popup plays Confirm, and keyboard Left/Right on Toggle/Dropdown plus Up/Down on ListView sound
    {
        ui::Document doc;
        JAGE_CHECK(doc.add_stylesheet(":root { sound-focus: ui/focus; sound-confirm: ui/confirm; sound-cancel: ui/cancel; }", "kb.uss"));
        JAGE_CHECK(doc.load_markup(
            "<UI>"
            "<Toggle name=\"tog\" style=\"width: 100px; height: 28px\"/>"
            "<Dropdown name=\"dd\" choices=\"One,Two,Three\" style=\"width: 120px; height: 28px\"/>"
            "<ListView name=\"lv\" style=\"width: 120px; height: 80px\">"
            "<Label class=\"jage-list__item\" text=\"A\" style=\"height: 24px\"/>"
            "<Label class=\"jage-list__item\" text=\"B\" style=\"height: 24px\"/>"
            "</ListView>"
            "</UI>"));
        doc.set_size(300, 240);
        JAGE_CHECK(doc.update());
        std::vector<ui::UiSoundEvent> events;
        doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

        ui::Element* tog = doc.find("tog");
        ui::Element* dd = doc.find("dd");
        ui::Element* lv = doc.find("lv");
        JAGE_CHECK(tog != nullptr && dd != nullptr && lv != nullptr);
        if (tog == nullptr || dd == nullptr || lv == nullptr) return;

        // Dropdown open click and Escape cancel
        const ui::PointerEvent dclick = click_at(*dd);
        doc.pointer_down(dclick);
        events.clear();
        doc.pointer_up(dclick);
        JAGE_CHECK(doc.has_open_dropdown());
        JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);
        events.clear();
        ui::KeyEvent esc; esc.key = ui::Key::Escape;
        (void)doc.key_down(esc);
        JAGE_CHECK(!doc.has_open_dropdown());
        JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Cancel);

        // Toggle Left/Right
        doc.set_focus_visible(false);
        doc.focus(tog);
        events.clear();
        ui::KeyEvent right; right.key = ui::Key::Right;
        (void)doc.key_down(right);
        JAGE_CHECK(tog->checked() && events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);
        events.clear();
        (void)doc.key_down(right);  // already checked -> no change, no sound
        JAGE_CHECK(events.empty());

        // Dropdown Left/Right
        doc.set_focus_visible(false);
        doc.focus(dd);
        events.clear();
        (void)doc.key_down(right);
        JAGE_CHECK(dd->selected_index() == 1 && events.size() == 1 && events[0] == ui::UiSoundEvent::Confirm);

        // ListView Up/Down
        doc.set_focus_visible(false);
        doc.focus(lv);
        events.clear();
        ui::KeyEvent down; down.key = ui::Key::Down;
        (void)doc.key_down(down);
        JAGE_CHECK(lv->selected_index() == 1 && events.size() == 1 && events[0] == ui::UiSoundEvent::Focus);
    }
}

// pointer-only surfaces (look area, virtual stick) and touch swipes starting on a ScrollView row play no Press.
JAGE_TEST(sounds, pointer_only_surfaces_and_touch_scroll_swipes_play_no_press_sound) {
    ui::Document doc;
    JAGE_CHECK(doc.add_stylesheet(":root { sound-press: ui/press; }", "press.uss"));
    JAGE_CHECK(doc.load_markup(
        "<UI>"
        "<VisualElement name=\"stick\" style=\"width: 100px; height: 100px\"/>"
        "<ScrollView name=\"sv\" style=\"width: 120px; height: 60px\">"
        "<Button name=\"row\" style=\"width: 100px; height: 40px\"/>"
        "<VisualElement style=\"width: 100px; height: 160px\"/>"
        "</ScrollView>"
        "</UI>"));
    doc.set_size(300, 240);
    JAGE_CHECK(doc.update());
    std::vector<ui::UiSoundEvent> events;
    doc.on_sound = [&](const ui::Element&, ui::UiSoundEvent ev, std::string_view, std::string_view) { events.push_back(ev); };

    ui::Element* stick = doc.find("stick");
    ui::Element* row = doc.find("row");
    JAGE_CHECK(stick != nullptr && row != nullptr);
    if (stick == nullptr || row == nullptr) return;
    bool saw_pointer = false;
    stick->on_pointer = [&](ui::Element&, const ui::PointerEventRef&) { saw_pointer = true; };

    doc.pointer_down(click_at(*stick, true));
    JAGE_CHECK(saw_pointer && events.empty());
    doc.pointer_up(click_at(*stick, true));  // the stick holds the pointer until its release

    ui::PointerEvent swipe = click_at(*row, true);
    doc.pointer_down(swipe);
    JAGE_CHECK(row->has_pseudo(ui::Pseudo::Active) && events.empty());
    swipe.y -= 12.0f;
    doc.pointer_move(swipe);
    doc.pointer_up(swipe);
    JAGE_CHECK(events.empty());
    JAGE_CHECK(doc.update());

    doc.pointer_down(click_at(*row, false));
    JAGE_CHECK(events.size() == 1 && events[0] == ui::UiSoundEvent::Press);
}

JAGE_TEST(sounds, registered_clip_and_sound_group_play_through_resolver) {
    ui::clear_ui_sound_cache();
    au::Engine eng;
    JAGE_CHECK(start_offline(eng));

    const au::ClipRef clip = make_tone_clip("ui-reg", 740.0f);
    JAGE_CHECK(clip != nullptr);
    ui::register_ui_sound_clip("theme/click", clip);

    au::SoundGroupDesc gd;
    gd.id = "ui.group.accept";
    gd.variations.push_back(au::Variation{clip});
    JAGE_CHECK(eng.define_group(gd) != 0);

    ui::UiSoundStats stats;
    const auto v1 = ui::play_ui_sound("theme/click", {}, &stats, &eng);
    JAGE_CHECK(v1.valid() && render_rms(eng) > 0.05f);
    flush_silence(eng);

    const auto v2 = ui::play_ui_sound("ui.group.accept", {}, &stats, &eng);
    JAGE_CHECK(v2.valid() && render_rms(eng) > 0.05f);
    JAGE_CHECK(stats.played == 2 && stats.missing == 0);

    ui::unregister_ui_sound_clip("theme/click");
    eng.stop();
    ui::clear_ui_sound_cache();
}

JAGE_TEST(sounds, cli_ui_sounds_reports_theme_and_overrides_as_json) {
    const jage::test::TempDir dir("ui-sounds-cli");
    const std::string theme = p::join(dir.path(), "theme.json");
    const std::string markup = p::join(dir.path(), "menu.uxml");
    const std::string sheet = p::join(dir.path(), "menu.uss");
    JAGE_CHECK(p::write_text(theme,
        "{\n"
        "  \"format\": \"jage-ui-theme\",\n"
        "  \"stylesheets\": [],\n"
        "  \"sounds\": {\"focus\": \"sfx/focus.wav\", \"confirm\": \"sfx/ok.wav\", \"cancel\": \"sfx/back.wav\"}\n"
        "}\n"));
    JAGE_CHECK(p::write_text(sheet, ".quiet { sound-confirm: none; }\n"));
    JAGE_CHECK(p::write_text(markup, "<UI><Button name=\"ok\"/><Button name=\"silent\" class=\"quiet\"/></UI>\n"));

    const jage::core::Command* cmd = jage::core::find_command("ui");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view args[] = {"sounds", markup, "--theme", theme, "--style", sheet, "--json"};
    JAGE_CHECK(cmd->fn(args) == 0);
}

JAGE_TEST(sounds, cli_theme_reads_its_sheets_only_below_its_own_folders) {
    const jage::test::TempDir dir("ui-theme-reach");
    const std::string project = p::join(dir.path(), "game"), ui_dir = p::join(project, "assets/ui");
    const std::string theme = p::join(ui_dir, "theme.json"), markup = p::join(ui_dir, "menu.xml"), outside = p::join(dir.path(), "outside.uss");
    JAGE_CHECK(p::create_directories(ui_dir));
    JAGE_CHECK(p::write_text(p::join(project, "project.json"), "{}\n") && p::write_text(markup, "<UI><Button name=\"ok\"/></UI>\n"));
    JAGE_CHECK(p::write_text(p::join(ui_dir, "inside.uss"), "Button { width: 10px; }\n") && p::write_text(outside, "Button { width: 20px; }\n"));
    const jage::core::Command* cmd = jage::core::find_command("ui");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view args[] = {"validate", markup, "--theme", theme};
    const auto with_sheet = [&](const std::string& sheet) {
        JAGE_CHECK(p::write_text(theme, "{\"format\": \"jage-ui-theme\", \"stylesheets\": [\"" + sheet + "\"]}\n"));
        return cmd->fn(args);
    };
    JAGE_CHECK(with_sheet("ui/inside.uss") == 0);
    JAGE_CHECK(with_sheet("inside.uss") == 0);
    JAGE_CHECK(with_sheet("../../../outside.uss") == 1);
    JAGE_CHECK(with_sheet(p::normalize(outside)) == 1);
}
