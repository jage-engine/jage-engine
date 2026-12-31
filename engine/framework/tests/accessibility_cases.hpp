struct AccessibleGame : Game {
    Profile isolation;
    StandardSettings standard;
    std::string error;
    explicit AccessibleGame(std::string profile = "desktop", std::string_view extra = {})
        : Game(std::move(profile)), standard(options()) {
        const auto json = R"({"format":"jage-settings","version":1,"settings":[])" + std::string(extra) + "}";
        JAGE_CHECK(registry.install(json, error, &standard));
        stack.bind(&registry);
    }
    static StandardOptions options() {
        StandardOptions result;
        result.mixer = &audio::engine();
        return result;
    }
    void set(std::string_view key, std::string_view value) {
        JAGE_CHECK(registry.set(key, value, error));
    }
    void open(std::string_view area) {
        JAGE_CHECK(open_settings(stack, area));
        doc().set_size(1920, 1080);
        frame();
        frame();
    }
};

JAGE_TEST(accessibility, described_difficulty_changes_hint_and_simulation) {
    AccessibleGame g("desktop", R"(,"difficulty":[{"id":"calm","label":"Calm","description":"No storms"},{"id":"rough","label":"Rough","description":"Daily storms"}])");
    g.open("game");
    auto* choice = g.doc().find("game.difficulty");
    JAGE_CHECK(choice);
    if (!choice) return;
    g.doc().focus(choice);
    g.frame();
    JAGE_CHECK(g.doc().find("hint")->text() == "No storms");
    g.set("game.difficulty", "rough");
    g.frame();
    JAGE_CHECK(g.doc().find("hint")->text() == "Daily storms");
    JAGE_CHECK(g.registry.simulation_values().contains("game.difficulty"));
    JAGE_CHECK(describe(*g.registry.find("game.difficulty")).find("hint")->as_string() == "Daily storms");
}

JAGE_TEST(accessibility, custom_volume_controls_and_chat_narration_sink) {
    for (const auto* bus : {"music", "effects", "ambience", "voice", "narration", "interface"}) {
        audio::BusDesc desc;
        desc.id = bus;
        audio::engine().define_bus(desc);
    }
    AccessibleGame g;
    for (const auto* bus : {"master", "music", "effects", "ambience", "voice", "narration", "interface"}) {
        g.set(std::string("audio.volume.") + bus, "55");
        const auto mute = std::string("audio.mute.") + bus;
        g.set(mute, "true");
        JAGE_CHECK(audio::engine().user_volume(bus) == 0);
        g.set(mute, "false");
        JAGE_CHECK(audio::engine().user_volume(bus) == 0.55f);
    }
    g.open("audio");
    auto* slider = g.doc().find("audio.volume.master");
    JAGE_CHECK(slider);
    if (slider) (void)g.doc().submit(*slider);
    JAGE_CHECK(audio::engine().user_volume("master") == 0);
    g.registry.reset("audio");
}

JAGE_TEST(accessibility, stereo_mono_and_surround_are_device_bounded) {
    auto& engine = audio::engine();
    audio::EngineDesc desc;
    desc.device = "offline";
    desc.channels = 8;
    std::string error;
    JAGE_CHECK(engine.start(desc, error));
    {
        AccessibleGame g;
        g.set("audio.speakers", "5.1");
        g.set("audio.speakers", "7.1");
        g.set("audio.mono", "true");
        const auto* row = g.registry.find("audio.speakers");
        JAGE_CHECK(row && row->desc.enabled && !row->desc.enabled());
        g.set("audio.mono", "false");
        g.set("audio.speakers", "stereo");
    }
    engine.stop();
    AccessibleGame stereo;
    JAGE_CHECK(!stereo.registry.visible("audio.speakers") && stereo.registry.visible("audio.mono"));
}

JAGE_TEST(accessibility, adjustable_text_size_and_handheld_contrast) {
    AccessibleGame g("handheld");
    g.open("accessibility");
    auto* text = g.doc().find("hint");
    JAGE_CHECK(text->style().font_size >= 23);
    g.set("accessibility.text_size", "175");
    g.set("accessibility.contrast", "high");
    g.frame();
    g.frame();
    JAGE_CHECK(text->style().font_size >= 38);
    JAGE_CHECK(g.doc().root().has_class("jage-opaque"));
    g.doc().set_size(3840, 2160);
    g.frame();
    g.frame();
    JAGE_CHECK(text->style().font_size >= 76);
}

JAGE_TEST(accessibility, color_alternatives_and_maximum_focus) {
    AccessibleGame g("desktop", R"(,"signals":[{"id":"danger","label":"Danger","color":"#da0033"}])");
    g.open("accessibility");
    g.set("accessibility.signal.danger", "sky");
    g.set("accessibility.focus", "off");
    g.set("accessibility.contrast", "maximum");
    g.frame();
    g.frame();
    JAGE_CHECK(g.doc().root().has_class("jage-focus-marker"));
    JAGE_CHECK(g.doc().root().has_class("jage-opaque"));
    auto* swatch = g.doc().find("swatch.danger");
    JAGE_CHECK(swatch && swatch->style().background_color.b > 0.7f);
}

JAGE_TEST(accessibility, subtitle_options_are_independent_and_live) {
    AccessibleGame g;
    g.open("subtitles");
    g.set("subtitles.enabled", "true");
    g.set("subtitles.speaker", "true");
    g.set("subtitles.size", "200");
    g.set("subtitles.opacity", "20");
    g.set("subtitles.color", "contrast");
    g.set("subtitles.captions", "true");
    g.frame();
    g.frame();
    auto* preview = g.doc().find("subtitle-preview");
    JAGE_CHECK(preview && preview->style().background_color.a == 1 && preview->style().font_size >= 44 && preview->text().contains(":"));
}

JAGE_TEST(accessibility, camera_comfort_and_instant_motion) {
    AccessibleGame g;
    g.set("display.shake", "0");
    g.set("display.bob", "0");
    g.set("display.blur", "false");
    g.set("display.camera_speed", "200");
    g.set("display.auto_camera", "false");
    g.set("accessibility.reduced_motion", "true");
    g.files["main.xml"] = R"(<UI><Style src="fade.uss"/><Button name="a"/></UI>)";
    g.files["fade.uss"] = ":root { transition: opacity 2s; } .jage-screen--exiting { opacity: 0; }";
    JAGE_CHECK(g.stack.push("main") && g.stack.pop() && !g.stack.depth());
}

JAGE_TEST(accessibility, input_timing_global_and_per_action) {
    AccessibleGame g("desktop", R"(,"timing":[{"id":"row","label":"Row","mash":true,"hold":true}])");
    g.set("controls.hold_mash", "true");
    g.set("controls.toggle_hold", "true");
    g.set("controls.hold_mash.row", "off");
    g.set("controls.toggle_hold.row", "on");
    JAGE_CHECK(!g.registry.set("controls.hold_mash.unknown", "on", g.error));
}

JAGE_TEST(accessibility, keyboard_only_changes_scale_and_reaches_back) {
    AccessibleGame g;
    g.open("accessibility");
    auto* size = g.doc().find("accessibility.text_size");
    JAGE_CHECK(size);
    if (!size) return;
    g.doc().focus(size);
    JAGE_CHECK(g.doc().key_down({ui::Key::Right}));
    g.frame();
    JAGE_CHECK(std::get<double>(*g.registry.get("accessibility.text_size")) == 125);
    JAGE_CHECK(g.doc().key_down({ui::Key::Escape}));
    g.frame();
    JAGE_CHECK(!g.stack.depth());
}

void tap(AccessibleGame& g, std::string_view id, bool finger) {
    auto* item = g.doc().find(id);
    JAGE_CHECK(item);
    if (!item) return;
    const auto box = item->box().world;
    ui::PointerEvent event;
    event.x = box.x + box.width * 0.5f;
    event.y = box.y + box.height * 0.5f;
    event.button = ui::PointerButton::Left;
    event.touch = finger;
    event.pointer_type = finger ? ui::PointerType::Touch : ui::PointerType::Mouse;
    g.doc().pointer_down(event);
    g.doc().pointer_up(event);
    g.frame();
}

JAGE_TEST(accessibility, mouse_only_caption_mutes_then_back) {
    AccessibleGame g;
    g.open("audio");
    tap(g, "label.audio.volume.master", false);
    JAGE_CHECK(std::get<bool>(*g.registry.get("audio.mute.master")));
    g.registry.reset("audio");
    tap(g, "back", false);
    JAGE_CHECK(!g.stack.depth());
}

JAGE_TEST(accessibility, touch_only_subtitles_and_back) {
    AccessibleGame g;
    g.open("subtitles");
    tap(g, "subtitles.captions", true);
    JAGE_CHECK(g.registry.visible("subtitles.captions") && std::get<bool>(*g.registry.get("subtitles.captions")));
    tap(g, "back", true);
    JAGE_CHECK(!g.stack.depth());
}

JAGE_TEST(accessibility, rejects_incomplete_declarations) {
    for (const auto* rows : {R"("difficulty":[{"id":"a","label":"A"}])", R"("signals":[{"id":"bad","label":"Bad","color":"red"}])",
                             R"("timing":[{"id":"jump","label":"Jump"}])"}) {
        StandardSettings standard({});
        Settings s;
        std::string error;
        JAGE_CHECK(!s.install(std::string(R"({"format":"jage-settings","version":1,"settings":[],)") + rows + "}", error, &standard));
        JAGE_CHECK(!error.empty() && s.rows().empty());
    }
}

JAGE_TEST(accessibility, narrated_menus_and_nonvisual_context_changes) {
    AccessibleGame g;
    std::vector<std::string> speech;
    g.stack.reader_events.speak = [&](std::string_view text) { speech.emplace_back(text); };
    g.files["main.xml"] = R"(<UI><Image alt="Harbour"/><Label role="heading" text="Warning"/><Label text="Read this"/>
      <Button name="a" text="Continue"/><TextField name="private" password="true" text="never-read"/>
      <Button name="b" text="Skip"/><Label role="notice" name="notice"/></UI>)";
    JAGE_CHECK(g.stack.push("main"));
    if (!g.stack.depth()) return;
    JAGE_CHECK(speech.size() == 1 && speech.back().contains("Harbour") && speech.back().contains("Warning") &&
               speech.back().contains("Read this") && speech.back().contains("Continue, button") && !speech.back().contains("never-read"));
    g.frame();
    JAGE_CHECK(speech.size() == 1);
    g.doc().focus(g.doc().find("b"));
    g.frame();
    JAGE_CHECK(!speech.empty() && speech.back() == "Skip, button");
    g.doc().find("notice")->set_text("Saved");
    g.frame();
    JAGE_CHECK(!speech.empty() && speech.back() == "Saved");
    Dialog dialog;
    dialog.title = "jage.settings.title";
    dialog.body = "jage.settings.ask";
    JAGE_CHECK(confirm(g.stack, dialog, [](bool) {}));
    JAGE_CHECK(!speech.empty() && speech.back().starts_with("Settings, ") && speech.back().ends_with("Confirm, button"));
    g.frame(3600);
    JAGE_CHECK(g.stack.depth() == 2 && g.stack.back());
    JAGE_CHECK(!speech.empty() && speech.back().contains("Skip, button"));
}

#if !defined(__APPLE__) && !defined(_WIN32)
// The accessibility manager of a phone: its word on a reader counts, not that there is a manager, and a menu's frames do not each ask for it.
JAGE_TEST(accessibility, a_phone_is_asked_for_its_reader_at_once_and_then_once_a_second) {
    namespace java = platform::java;
    static bool exploring;
    static int asked;
    exploring = false;
    asked = 0;
    java::fake::Fake phone;
    java::fake::install_world(phone);
    auto& manager = phone.define("android.view.accessibility.AccessibilityManager");
    phone.method(manager, "isTouchExplorationEnabled", "()Z", false, [](java::fake::Fake&, java::fake::Object*, const java::detail::Slot*) {
        ++asked;
        java::detail::Slot answer{};
        answer.z = exploring ? 1 : 0;
        return answer;
    });
    phone.method(*phone.find("com.example.TestActivity"), "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", false,
                 [](java::fake::Fake& f, java::fake::Object*, const java::detail::Slot*) {
        java::detail::Slot answer{};
        answer.l = f.local(f.make(*f.find("android.view.accessibility.AccessibilityManager")));
        return answer;
    });
    java::detail::set_backend(&phone);
    constexpr std::int64_t second = 1'000'000'000, frame = second / 60, begin = 5 * second;
    TouchExploration reader;
    JAGE_CHECK(java::available() && !reader.on(begin) && asked == 1);
    exploring = true;
    for (int i = 1; i < 60; ++i) JAGE_CHECK(!reader.on(begin + i * frame));
    JAGE_CHECK(asked == 1);
    JAGE_CHECK(reader.on(begin + second) && asked == 2);
    exploring = false;
    JAGE_CHECK(reader.on(begin + 2 * second - 1) && asked == 2);
    JAGE_CHECK(!reader.on(begin + 2 * second) && asked == 3);
    exploring = true;
    TouchExploration next;  // the first question of a run waits for nothing
    JAGE_CHECK(next.on(begin + 2 * second) && asked == 4);
    java::detail::set_backend(nullptr);
}
#endif

JAGE_TEST(accessibility, reader_names_slider_value_state_and_binding) {
    AccessibleGame g;
    std::string line;
    g.stack.reader_events.speak = [&](std::string_view text) { line = text; };
    g.open("audio");
    g.doc().focus(g.doc().find("audio.volume.master"));
    g.set("audio.volume.master", "60");
    g.frame();
    JAGE_CHECK(line.contains("Master volume, slider, 60%"));
    g.set("audio.mute.master", "true");
    g.frame();
    JAGE_CHECK(line.contains("muted"));
    g.registry.reset("audio");
    g.files["main.xml"] = R"(<UI><Button role="binding" name="a" text="Jump, Space"/></UI>)";
    JAGE_CHECK(g.stack.push("main"));
    g.doc().find("a")->set_enabled(false);
    const auto nodes = reader_tree(g.doc(), &g.registry);
    JAGE_CHECK(nodes.size() == 1 && nodes.front().id == "a" && nodes.front().disabled && nodes.front().role == "binding");
}

JAGE_TEST(accessibility, hold_mash_and_toggle_at_your_own_pace) {
    AccessibleGame g("desktop", R"(,"timing":[{"id":"row","label":"Row","mash":true,"hold":true}])");
    g.set("controls.hold_mash", "true");
    g.set("controls.toggle_hold.row", "on");
    InputTiming input;
    input.sample(g.registry, "row", true, true, 0);
    input.sample(g.registry, "row", true, false, 1);
    JAGE_CHECK(input.presses() == 11 && input.presses(0.25) == 3);
    input.sample(g.registry, "row", false, false, 2);
    JAGE_CHECK(input.held() && input.presses(1) == 0);
    input.sample(g.registry, "row", true, true, 0);
    JAGE_CHECK(!input.held());
    input.sample(g.registry, "row", true, false, 2, true);
    JAGE_CHECK(input.presses() == 12 && !input.held());
    g.set("controls.hold_mash.row", "off");
    input.reset();
    input.sample(g.registry, "row", true, true, 0);
    input.sample(g.registry, "row", true, false, 2);
    JAGE_CHECK(input.presses() == 1);
}

JAGE_TEST(accessibility, mono_preserves_left_only_sound_on_both_channels) {
    auto& engine = audio::engine();
    audio::EngineDesc desc;
    desc.device = "offline";
    std::string error;
    JAGE_CHECK(engine.start(desc, error));
    AccessibleGame g;
    assets::AudioClip pcm;
    pcm.sample_rate = 48000;
    pcm.channels = 2;
    pcm.samples.resize(48000);
    for (std::size_t i = 0; i < pcm.samples.size(); i += 2) pcm.samples[i] = 0.5f;
    const auto clip = audio::make_clip(pcm, audio::ClipFormat::Float32, "jage.left", error);
    audio::PlaybackParams params;
    params.spatial = audio::SpatialMode::TwoD;
    std::uint32_t rate = 0, channels = 0;
    float left = 0, right = 0;
    JAGE_CHECK(engine.start_tap([&](std::span<const float> data) {
        if (data.size() >= 2) {
            left = data[data.size() - 2];
            right = data.back();
        }
    }, rate, channels, error));
    JAGE_CHECK(engine.play(clip, params).valid());
    engine.frame(0.1);
    JAGE_CHECK(left > 0 && right == 0);
    g.set("audio.mono", "true");
    engine.frame(0.1);
    JAGE_CHECK(left > 0 && right == left);
    g.set("audio.mono", "false");
    engine.frame(0.1);
    JAGE_CHECK(left > 0 && right == 0);
    engine.stop_tap();
    engine.stop();
}

JAGE_TEST(accessibility, value_halves_right_click_and_touch_swipe) {
    AccessibleGame g;
    g.open("accessibility");
    auto* choice = g.doc().find("accessibility.contrast");
    JAGE_CHECK(choice);
    if (!choice) return;
    auto gesture = [&](float from, float to, bool touch, ui::PointerButton button) {
        const auto box = choice->box().world;
        ui::PointerEvent event;
        event.x = box.x + box.width * from;
        event.y = box.y + box.height * 0.5f;
        event.touch = touch;
        event.pointer_type = touch ? ui::PointerType::Touch : ui::PointerType::Mouse;
        event.button = button;
        g.doc().pointer_down(event);
        event.x = box.x + box.width * to;
        g.doc().pointer_move(event);
        g.doc().pointer_up(event);
        g.frame();
        g.frame();
    };
    gesture(0.75f, 0.75f, false, ui::PointerButton::Left);
    JAGE_CHECK(choice->selected_index() == 1);
    gesture(0.75f, 0.75f, false, ui::PointerButton::Right);
    JAGE_CHECK(choice->selected_index() == 0);
    gesture(0.2f, 0.8f, true, ui::PointerButton::Left);
    JAGE_CHECK(choice->selected_index() == 1);
    gesture(0.2f, 0.2f, true, ui::PointerButton::Left);
    JAGE_CHECK(choice->selected_index() == 0);
}

JAGE_TEST(accessibility, marker_underline_and_disabled_strike_are_geometry) {
    AccessibleGame g;
    JAGE_CHECK(g.stack.push("main"));
    auto* item = g.doc().find("a");
    if (!item) return;
    g.doc().focus(item);
    auto triangles = [&] {
        g.frame();
        g.frame();
        ui::DrawList out;
        g.doc().paint_decoration(*item, out, {0, 0, 180, 52});
        return out.triangle_count();
    };
    JAGE_CHECK(triangles() == 0);
    g.set("accessibility.focus", "marker");
    JAGE_CHECK(triangles() > 0);
    g.set("accessibility.focus", "underline");
    JAGE_CHECK(triangles() > 0);
    g.set("accessibility.focus", "off");
    item->set_enabled(false);
    JAGE_CHECK(triangles() > 0);
}

JAGE_TEST(accessibility, vibration_can_be_reduced_and_disabled) {
    AccessibleGame g;
    auto& feedback = g.stack.feedback;
    float motor = 0;
    feedback.gamepad = [] { return 1u; };
    feedback.rumble = [&](std::uint32_t, float low, float) { motor = low; };
    feedback.request(Cue::Confirm, {});
    g.frame();
    const float full = motor;
    g.set("controls.reduce_vibration", "true");
    feedback.request(Cue::Confirm, {});
    g.frame();
    JAGE_CHECK(motor > 0 && motor < full);
    g.set("controls.vibration", "false");
    g.frame();
    JAGE_CHECK(motor == 0);
}
