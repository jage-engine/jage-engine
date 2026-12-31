#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/test/test.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/document.hpp"

namespace {
using namespace jage;
namespace b = scripting::bindings;
namespace sq = sequencer;

struct Rig {
    test::TempDir dir{"jage-subtitles", false};
    assets::Database db{dir.path()};
    ecs::World world;
    sq::Stage& stage = sq::Stage::of(world);
    sq::Settings settings;
    ui::Document* screen = nullptr;
    ecs::Entity hud{};

    bool open() {
        ui::link_ui_components();
        std::string error;
        if (!scene::Project::create(dir.path(), "labels", error) ||
            !platform::write_text(platform::join(dir.path(), "assets/screen.xml"),
                R"(<UI><Label name="title" style="opacity: 0.8; left: 6px;"/><Label name="subtitle"/><Label name="subtitle-speaker"/></UI>)") ||
            !db.open()) return false;
        db.scan();
        const auto asset = db.find_path("screen.xml");
        if (!asset) return false;
        b::bind_project(dir.path());
        b::bind_assets(&db);
        hud = world.create<ui::UiDocument>();
        world.get<ui::UiDocument>(hud)->markup.id = asset->id.value;
        settings.bindings.push_back({"hud", hud});
        screen = b::ui_document(b::ui_document_of(world, hud));
        return screen && screen->find("title") && screen->find("subtitle") && screen->find("subtitle-speaker");
    }

    sq::Handle play(std::string_view tracks) {
        const auto bytes = R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,
            "bindings":[{"name":"hud","kind":"scene"}],"tracks":[)" + std::string(tracks) + "]}";
        sq::Document doc;
        std::string error;
        if (!sq::load_document(bytes, "welcome.sequence.json", doc, error) || !doc.issues.empty()) return {};
        return stage.play(doc, settings);
    }

    ~Rig() {
        b::bind_assets(nullptr);
        b::bind_project({});
        b::reset();
    }
};

constexpr auto tracks = R"(
 {"id":1,"type":"ui","target":"hud","element":"title","property":"translate","keys":[{"t":0,"v":[0,0]},{"t":100,"v":[40,80]}]},
 {"id":2,"type":"ui","target":"hud","element":"title","property":"opacity","keys":[{"t":0,"v":0},{"t":100,"v":1}]},
 {"id":3,"type":"ui","target":"hud","element":"title","property":"visibility","keys":[{"t":0,"v":true},{"t":50,"v":false}]},
 {"id":4,"type":"ui","target":"hud","element":"title","property":"left","keys":[{"t":0,"v":20}]},
 {"id":5,"type":"ui","target":"hud","element":"missing","property":"width","keys":[{"t":0,"v":1}]})";
constexpr auto captions = R"({"id":7,"type":"subtitle","target":"hud",
 "cues":[{"start_ns":10,"end_ns":60,"term":"launch","speaker":"crew"},{"start_ns":60,"end_ns":100,"term":"sky"}]})";
}  // namespace

JAGE_TEST(ui, inline_values_seek_and_restore_on_skip_finish_and_stop) {
    Rig rig;
    JAGE_CHECK(rig.open());
    if (!rig.screen) return;
    auto* label = rig.screen->find("title");
    for (int end = 0; end < 3; ++end) {
        const auto handle = rig.play(tracks);
        JAGE_CHECK(handle.valid() && rig.stage.seek(handle, 50));
        rig.screen->update(0);
        const auto& style = label->style();
        JAGE_CHECK(style.opacity == 0.5f && style.left.value == 20 && style.visibility == ui::Visibility::Hidden);
        JAGE_CHECK(style.translate_x.value == 20 && style.translate_y.value == 40);
        JAGE_CHECK(rig.stage.seek(handle, 25));
        rig.screen->update(0);
        JAGE_CHECK(label->style().visibility == ui::Visibility::Visible && label->style().opacity == 0.25f);
        if (end == 0) JAGE_CHECK(rig.stage.skip(handle));
        if (end == 1) rig.stage.advance(75, 75);
        if (end == 2) JAGE_CHECK(rig.stage.stop(handle));
        rig.screen->update(0);
        JAGE_CHECK(label->style().opacity == 0.8f && label->style().left.value == 6 && label->style().translate_x.value == 0);
        if (end == 0) JAGE_CHECK(rig.stage.stop(handle));
        if (end == 1) JAGE_CHECK(rig.stage.state(handle) == sq::State::Invalid);
    }
}

JAGE_TEST(ui, captions_retranslate_while_paused_and_clear_in_gaps) {
    Rig rig;
    JAGE_CHECK(rig.open());
    if (!rig.screen) return;
    auto source = std::make_shared<text::LocalizationSource>();
    for (const char* code : {"en", "de"}) {
        source->add_language(code);
        auto& table = source->tables[code];
        table.entry("launch").value = std::string_view(code) == "de" ? "Start" : "Launch";
        table.entry("crew").value = std::string_view(code) == "de" ? "Pilotin" : "Pilot";
        table.entry("sky").value = "Sky";
    }
    auto language = std::make_shared<text::LocalizationManager>();
    language->add_source(source);
    language->set_language("en");
    rig.screen->set_localization(language);
    auto* line = rig.screen->find("subtitle");
    auto* who = rig.screen->find("subtitle-speaker");
    const auto h = rig.play(captions);
    JAGE_CHECK(h.valid() && line->text().empty());
    JAGE_CHECK(rig.stage.seek(h, 10) && line->text() == "Launch" && who->text() == "Pilot");
    JAGE_CHECK(rig.stage.pause(h, true));
    language->set_language("de");
    rig.stage.advance(0, 0);
    JAGE_CHECK(line->text() == "Start" && who->text() == "Pilotin");
    JAGE_CHECK(rig.stage.seek(h, 60) && line->text() == "Sky" && who->text().empty());
    JAGE_CHECK(rig.stage.seek(h, 9) && line->text().empty());
    JAGE_CHECK(rig.stage.seek(h, 55) && rig.stage.skip(h) && line->text().empty() && who->text().empty());
    JAGE_CHECK(rig.stage.stop(h));
}

JAGE_TEST(ui, input_and_hud_holds_overlap_without_taking_a_rebind_gate) {
    Rig rig;
    JAGE_CHECK(rig.open());
    if (!rig.screen) return;
    scripting::api().input_set_gate(JAGE_INPUT_GATE_KEYS);
    rig.settings.hold_input = true;
    rig.settings.hide_documents = {"hud"};
    const auto first = rig.play("");
    const auto second = rig.play("");
    JAGE_CHECK(first.valid() && second.valid() && b::screen_input_held());
    rig.screen->update(0);
    JAGE_CHECK(rig.screen->root().style().display == ui::Display::None);
    JAGE_CHECK(rig.stage.skip(first));
    rig.screen->update(0);
    JAGE_CHECK(b::screen_input_held() && b::input_gate() == (JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS));
    JAGE_CHECK(rig.screen->root().style().display == ui::Display::None);
    rig.stage.advance(100, 100);
    rig.screen->update(0);
    JAGE_CHECK(!b::screen_input_held() && b::input_gate() == JAGE_INPUT_GATE_KEYS);
    JAGE_CHECK(rig.screen->root().style().display == ui::Display::Flex);
    scripting::api().input_set_gate(0);
    JAGE_CHECK(rig.stage.state(first) == sq::State::Invalid && rig.stage.state(second) == sq::State::Invalid);
}

JAGE_TEST(ui, typed_layers_do_not_overwrite_inline_declarations) {
    ui::Document document;
    auto& node = document.root();
    node.set_inline_property("opacity", "0.75");
    using Id = ui::PropertyId;
    constexpr float alpha[]{0.25f}, scale[]{0.4f, 0.6f}, color[]{1, 0.5f, 0, 1};
    JAGE_CHECK(node.set_inline_value(Id::Opacity, alpha));
    JAGE_CHECK(!node.set_inline_value(Id::Translate, alpha));
    JAGE_CHECK(!node.set_inline_value(Id::Unknown, alpha));
    JAGE_CHECK(node.set_inline_value(Id::Scale, scale));
    JAGE_CHECK(node.set_inline_value(Id::Tint, color));
    node.set_inline_property("opacity", "0.9");
    document.update(0);
    JAGE_CHECK(node.style().opacity == 0.25f && node.style().scale_y == 0.6f && node.style().tint.g == 0.5f);
    node.remove_inline_value(Id::Opacity);
    document.update(0);
    JAGE_CHECK(node.style().opacity == 0.9f);
}


JAGE_TEST(ui, refreshing_a_paused_preview_never_calls_the_game_presenter) {
    Rig rig;
    JAGE_CHECK(rig.open());
    if (!rig.screen) return;
    rig.settings.preview = true;
    unsigned events = 0;
    sq::SubtitleSettings presenter;
    presenter.changed = [&](std::string_view, std::string_view) { ++events; };
    sq::set_subtitles(presenter);
    const auto h = rig.play(captions);
    JAGE_CHECK(h.valid() && rig.stage.pause(h, true) && rig.stage.seek(h, 20));
    presenter.scale = 1.5f;
    sq::set_subtitles(presenter);
    rig.stage.advance(0, 0);
    JAGE_CHECK(events == 0 && !rig.screen->find("subtitle")->text().empty());
    JAGE_CHECK(rig.stage.stop(h));
    sq::set_subtitles({});
}

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
