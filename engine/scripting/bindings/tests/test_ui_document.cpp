// The scene's UI documents (manual 13, "UI documents in a scene"), natively and through C#.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/types.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/world.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/element.hpp"
#include "jage/ui/text_layout.hpp"

struct UiBindingProbe {
    std::int32_t value = 0;
    std::int32_t locked = 0;
    std::int32_t unregistered = 0;
};
JAGE_COMPONENT(UiBindingProbe, 1) {
    JAGE_FIELD(value).range(0, 100);
    JAGE_FIELD(locked).read_only();
}

// version 1 counted the time in tenths
struct UiBindingPart { float time = 1; };
JAGE_STRUCT(UiBindingPart, 2) { JAGE_FIELD(time); }
JAGE_MIGRATION(UiBindingPart, 1)(jage::core::json::Value& v) {
    if (const auto* old = v.find("time")) v.set("time", jage::core::json::Value(old->as_double() * 10));
}
struct UiBindingDial { UiBindingPart part{}; };
JAGE_COMPONENT(UiBindingDial, 1) {
    b.presentation();
    JAGE_FIELD(part);
}

struct UiPresentationBindingProbe {
    std::int32_t value = 0;
};
JAGE_COMPONENT(UiPresentationBindingProbe, 1) {
    b.presentation();
    JAGE_FIELD(value).range(0, 100);
}

namespace {

namespace sc = jage::scripting;
namespace p = jage::platform;
namespace j = jage::core::json;
using jage::ui::UiDocument;

constexpr std::uint64_t kHud = 0x2571, kSheet = 0x2572, kFirst = 0x2573, kPanel = 0x2575, kBg = 0x257a, kBadPanel = 0x2579, kTargetPanel = 0x257b;
constexpr std::uint64_t kPrompt = 0x257c, kPrompt2 = 0x257d, kNamed = 0x257e, kWins = 0x2580, kOther = 0x2581;

JageWorld* g_presented = nullptr;
JageWorld* (*g_previous_row)() = nullptr;
JageWorld* presented_row() { return g_presented; }

// Keeps what is emitted while it lives, the clips' worker beside the test among those who emit.
class Warnings {
public:
    Warnings() {
        prev_ = jage::core::diagnostic_sink(&prev_user_);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* w = static_cast<Warnings*>(u);
            {
                const std::scoped_lock hold(w->lock_);
                if (d.severity == jage::core::Severity::Warning) w->messages_.emplace_back(d.message);
                if (d.severity == jage::core::Severity::Error) w->errors_.emplace_back(d.message);
            }
            if (w->prev_ != nullptr) w->prev_(d, w->prev_user_);
        }, this);
    }
    ~Warnings() { jage::core::set_diagnostic_sink(prev_, prev_user_); }
    Warnings(const Warnings&) = delete;
    Warnings& operator=(const Warnings&) = delete;
    [[nodiscard]] std::vector<std::string> messages() const { const std::scoped_lock hold(lock_); return messages_; }
    [[nodiscard]] std::size_t count(std::string_view part) const { return holding(messages_, part); }
    [[nodiscard]] std::size_t error_count(std::string_view part) const { return holding(errors_, part); }
private:
    [[nodiscard]] std::size_t holding(const std::vector<std::string>& lines, std::string_view part) const {
        const std::scoped_lock hold(lock_);
        std::size_t n = 0;
        for (const std::string& m : lines) n += m.find(part) != std::string::npos ? 1 : 0;
        return n;
    }
    mutable std::mutex lock_;
    std::vector<std::string> messages_, errors_;
    jage::core::DiagnosticSink prev_ = nullptr;
    void* prev_user_ = nullptr;
};

// A loose project of UI files bound to the services; the player's row answers the world a test names as presented.
struct Rig {
    jage::test::TempDir dir{"services-ui-document", false};
    std::unique_ptr<jage::assets::Database> db;
    bool ready = false;
    Rig(std::uint32_t width = 1920, std::uint32_t height = 1080) {
        jage::ui::link_ui_components();
        const std::string& root = dir.path();
        std::vector<std::uint8_t> ttf;
        if (!p::create_directories(p::join(root, "assets/ui/fonts")) || !p::read_file(p::join(jage::ui::engine_font_directory(), std::string(jage::ui::kChromeLatinFont)), ttf)) return;
        const auto put = [&](std::string_view rel, std::string_view text) { return p::write_text(p::join(root, rel), text); };
        const bool written =
            put("assets.manifest.json", R"({"version":1,"default_licence":"proprietary","entries":[)"
                R"({"id":"0000000000002571","path":"ui/hud.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002572","path":"ui/hud.uss","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002573","path":"ui/first.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002575","path":"ui/panel.json","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002576","path":"ui/theme.json","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002577","path":"ui/panel.uss","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002578","path":"ui/fonts/display.ttf","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002579","path":"ui/bad_panel.json","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257a","path":"ui/bg.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257b","path":"ui/target.panel.json","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257c","path":"ui/prompt.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257d","path":"ui/prompt2.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257e","path":"ui/named.xml","licence":"proprietary","settings":{}},)"
                R"({"id":"000000000000257f","path":"ui/named.uss","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002580","path":"ui/wins.uss","licence":"proprietary","settings":{}},)"
                R"({"id":"0000000000002581","path":"ui/other.xml","licence":"proprietary","settings":{}}]})") &&
            put("assets/ui/prompt.xml", R"(<UI><InputPrompt name="prompt" action="SvPrompts/Jump"/></UI>)") &&
            put("assets/ui/prompt2.xml", R"(<UI><VisualElement name="wrap"><InputPrompt name="prompt2" action="SvPrompts/Jump"/></VisualElement></UI>)") &&
            put("assets/ui/named.xml", R"(<UI><Style src="named.uss"/><Style src="missing.uss"/><VisualElement name="named" class="named"/></UI>)") &&
            put("assets/ui/named.uss", ".named { position: absolute; left: 0px; top: 0px; width: 30px; height: 20px; }\n") &&
            put("assets/ui/wins.uss", ".panel-bg { height: 32px; }\n") &&
            put("assets/ui/other.xml", R"(<UI><VisualElement name="other-box" style="position: absolute; left: 500px; top: 0px; width: 100px; height: 100px; background-color: #00ff00"/></UI>)") &&
            put("assets/ui/hud.xml", R"(<UI><VisualElement name="box" class="box"/><Label name="title" text="Scene HUD" style="position: absolute; left: 400px; top: 300px"/>)"
                R"(<Button name="press" text="Press" style="position: absolute; left: 600px; top: 400px; width: 100px; height: 40px"/></UI>)") &&
            put("assets/ui/hud.uss", ".box { position: absolute; left: 0px; top: 0px; width: 200px; height: 100px; background-color: #ff0000; }\n") &&
            put("assets/ui/first.xml", R"(<UI><Label name="first" text="First HUD" style="position: absolute; left: 900px; top: 500px"/></UI>)") &&
            put("assets/ui/panel.json", R"({"format":"jage-panel-settings","version":1,"name":"PackPanel","theme":"0000000000002576",)"
                R"("scale_mode":"scale-with-screen-size","scale":1.0,"reference_resolution":[160,80],"screen_match_mode":"shrink","match":1.0,)"
                R"("reference_dpi":255.0,"fallback_dpi":96.0,"sort_order":7.0,"clear_color":false,)"
                R"("fonts":[{"family":"PackDisplay","path":"ui/fonts/display.ttf"}]})") &&
            put("assets/ui/theme.json", R"({"format":"jage-ui-theme","version":1,"stylesheets":["ui/panel.uss"]})") &&
            put("assets/ui/panel.uss", ".panel-bg { position: absolute; left: 0px; top: 0px; width: 64px; height: 64px; }\n") &&
            put("assets/ui/bad_panel.json", R"({"format":"jage-panel-settings","version":1,"name":"BadPanel","fonts":[{"family":"MissingFont","path":"ui/fonts/missing.ttf"}]})") &&
            put("assets/ui/bg.xml", R"(<UI><VisualElement name="bg" class="panel-bg"/></UI>)") &&
            put("assets/ui/target.panel.json", R"({"format":"jage-panel-settings","version":1})") &&
            p::write_file(p::join(root, "assets/ui/fonts/display.ttf"), ttf);
        if (!written) return;
        db = std::make_unique<jage::assets::Database>(root);
        if (!db->open()) return;
        db->ensure_indexed();
        sc::bindings::reset();
        sc::bindings::bind_project(root);
        sc::bindings::bind_assets(db.get());
        sc::bindings::bind_window(0, width, height, 1);
        g_previous_row = sc::api().player_presented_world;
        sc::provide([](JageApi& t) { t.player_presented_world = &presented_row; });
        ready = true;
    }
    ~Rig() {
        g_presented = nullptr;
        sc::provide([](JageApi& t) { t.player_presented_world = g_previous_row; });
        sc::bindings::reset();
        sc::bindings::bind_assets(nullptr);
        sc::bindings::bind_project({});
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    static void present(jage::ecs::World* w) { g_presented = w != nullptr ? sc::handle(*w) : nullptr; }
    static void frame() { sc::bindings::frame(1.0f / 60.0f); }
};

jage::ecs::Entity hud_entity(jage::ecs::World& w, const UiDocument& value) {
    const jage::ecs::Entity e = w.create();
    JAGE_CHECK(w.set(e, value));
    return e;
}

UiDocument hud(std::uint64_t markup = kHud) {
    UiDocument c;
    c.markup.id = markup;
    c.stylesheet.id = kSheet;
    return c;
}

JageUiPanel panel_of(std::uint64_t doc) {
    JageUiPanel panel{};
    sc::api().ui_document_panel(doc, &panel);
    return panel;
}

bool picks(float x, float y, std::string* name = nullptr) {
    sc::bindings::UiPickInfo info;
    const bool hit = sc::bindings::pick_screen_ui(x, y, info);
    if (name != nullptr) *name = info.element_name;
    return hit;
}

std::string attribute_of(std::uint64_t doc, const char* selector, const char* key) {
    const JageApi& a = sc::api();
    std::uint64_t element = 0;
    if (a.ui_element_query(a.ui_document_root(doc), selector, static_cast<std::uint32_t>(std::strlen(selector)), &element, 1) != 1) return "missing";
    char* text = nullptr;
    const std::uint32_t n = a.ui_element_attribute_snapshot(element, key, static_cast<std::uint32_t>(std::strlen(key)), &text);
    std::string out = text != nullptr && n != 0xFFFFFFFFu ? std::string(text, n) : std::string();
    a.memory_free(text);
    return out;
}

// a host's frame with game code: the simulation's step, the services, the managed frame end
void script_frame(sc::ScriptHost& host, jage::sim::Simulation& sim) {
    host.begin_frame();
    (void)sim.frame(16'666'667);
    sc::bindings::frame(1.0f / 60.0f);
    host.end_frame(1.0f / 60.0f);
}

j::Value document_data(std::uint64_t doc) {
    char* text = nullptr;
    const std::uint32_t n = sc::api().ui_document_data_snapshot(doc, &text);
    j::Value data;
    j::ParseError pe;
    if (text == nullptr || !j::parse(std::string_view(text, n), data, pe)) data = j::Value();
    sc::api().memory_free(text);
    return data;
}

}  // namespace

JAGE_TEST(ui_document, monitors_with_a_missing_sheet_stay_clear_until_the_asset_is_replaced) {
    Rig rig;
    if (!rig.ready) { JAGE_CHECK(false); return; }
    Warnings diagnostics;
    jage::ecs::World world;
    Rig::present(&world);
    for (int i = 0; i < 2; ++i) {
        const auto board = world.create<jage::ui::WorldPanel>();
        auto& panel = *world.get<jage::ui::WorldPanel>(board);
        panel.markup.id = kHud;
        panel.style.id = 0xDEAD;
        const auto document = [&]() { return sc::bindings::ui_document(sc::bindings::ui_document_of(world, board)); };
        JAGE_CHECK(document() && !document()->find("press"));
        panel.style.id = kSheet;
        JAGE_CHECK(document() && document()->find("press"));
        JAGE_CHECK(world.set(board, hud(kFirst)));
        JAGE_CHECK(document() && document()->find("first") && !document()->find("press"));
    }
    JAGE_CHECK(diagnostics.error_count("fix style") == 1);
}

JAGE_TEST(ui_document, a_struct_written_through_a_binding_is_of_its_types_current_version) {
    sc::bindings::reset();
    jage::ecs::World world;
    const jage::ecs::Entity entity = world.create<UiBindingDial>();
    const JageApi& api = sc::api();
    const std::uint64_t document = api.ui_document_create(32, 32);
    JAGE_CHECK(sc::bindings::ui_bind_component(document, "dial.part", world, entity, jage::ecs::type_id<UiBindingDial>(), "part"));
    const std::string_view given = R"({"time": 4})", old = R"({"$v": 1, "time": 4})";
    JAGE_CHECK(api.ui_document_set_value(document, "dial.part", 9, given.data(), static_cast<std::uint32_t>(given.size())) != 0);
    JAGE_CHECK(world.get_read<UiBindingDial>(entity)->part.time == 4);
    JAGE_CHECK(api.ui_document_set_value(document, "dial.part", 9, old.data(), static_cast<std::uint32_t>(old.size())) != 0);
    JAGE_CHECK(world.get_read<UiBindingDial>(entity)->part.time == 40);
    api.ui_document_destroy(document);
}

JAGE_TEST(ui_document, a_document_takes_the_markup_and_the_sheets_with_a_fault_in_them) {
    sc::bindings::reset();
    Warnings diagnostics;
    const JageApi& api = sc::api();
    const std::string_view markup = R"(<UI><Label name="value" class="wide" text="kept"/></UI>)", name = "ui/theme.uss";
    const std::string_view sheet = ".wide { text-glow: 3px; width: 50px; }\n.wide:glowing { width: 1px; }", good = ".wide { width: 60px; }";
    const auto size = [](std::string_view text) { return static_cast<std::uint32_t>(text.size()); };
    for (int pass = 0; pass < 2; ++pass) {
        const std::uint64_t document = api.ui_document_create(320, 120);
        JAGE_CHECK(api.ui_document_add_style(document, sheet.data(), size(sheet), name.data(), size(name)) == 1);
        // the sheet's faults are no fault of the markup
        JAGE_CHECK(api.ui_document_load(document, markup.data(), size(markup)) == 1);
        jage::ui::Document* live = sc::bindings::ui_document(document);
        JAGE_CHECK(live != nullptr && live->find("value") != nullptr);
        if (live == nullptr || live->find("value") == nullptr) return;
        (void)live->update();
        JAGE_CHECK(live->find("value")->box().rect.width == 50 && live->issues().size() == 2);
        JAGE_CHECK(api.ui_document_replace_style(document, name.data(), size(name), good.data(), size(good)) == 1);
        const std::string_view open = ".wide { width: 70px;";
        JAGE_CHECK(api.ui_document_replace_style(document, name.data(), size(name), open.data(), size(open)) == 0);
        const std::string_view broken = "<UI><Label>";
        JAGE_CHECK(api.ui_document_load(document, broken.data(), size(broken)) == 0);
        (void)live->update();
        JAGE_CHECK(live->find("value") != nullptr && live->find("value")->box().rect.width == 60);
        api.ui_document_destroy(document);
        JAGE_CHECK(api.ui_document_add_style(document, good.data(), size(good), name.data(), size(name)) == 0);
        JAGE_CHECK(diagnostics.count("unknown declaration text-glow: 3px") == (pass == 0 ? 1u : 2u));
    }
}

JAGE_TEST(ui_document, component_fields_refresh_by_change_version_and_write_back_without_stale_entities) {
    sc::bindings::reset();
    Warnings diagnostics;
    jage::ecs::World world;
    const jage::ecs::Entity entity = world.create<UiBindingProbe, UiPresentationBindingProbe>();
    *world.get<UiBindingProbe>(entity) = UiBindingProbe{7, 11, 77};
    *world.get<UiPresentationBindingProbe>(entity) = UiPresentationBindingProbe{3};
    const JageApi& api = sc::api();
    const std::uint64_t document = api.ui_document_create(320, 120);
    const std::string_view markup = R"(<UI><Label name="value" bind="stats.value"/><TextField name="edit" bind="stats.value"/><Label name="locked" bind="stats.locked"/><TextField name="present-edit" bind="present.value"/><Label name="json" bind="json.kept"/></UI>)";
    const std::string_view data = R"({"stats":{"value":999},"json":{"kept":"fallback"}})";
    JAGE_CHECK(document != 0 && api.ui_document_load(document, markup.data(), static_cast<std::uint32_t>(markup.size())) != 0);
    JAGE_CHECK(api.ui_document_set_data(document, data.data(), static_cast<std::uint32_t>(data.size())) != 0);
    JAGE_CHECK(sc::bindings::ui_bind_component(document, "stats.value", world, entity, jage::ecs::type_id<UiBindingProbe>(), "value"));
    JAGE_CHECK(sc::bindings::ui_bind_component(document, "stats.locked", world, entity, jage::ecs::type_id<UiBindingProbe>(), "locked", false));
    JAGE_CHECK(sc::bindings::ui_bind_component(document, "present.value", world, entity,
                                                jage::ecs::type_id<UiPresentationBindingProbe>(), "value"));
    JAGE_CHECK(!sc::bindings::ui_bind_component(document, "stats.missing", world, entity, jage::ecs::type_id<UiBindingProbe>(), "missing"));
    JAGE_CHECK(!sc::bindings::ui_bind_component(document, "stats.locked-write", world, entity, jage::ecs::type_id<UiBindingProbe>(), "locked"));
    JAGE_CHECK(diagnostics.count("stats.missing") == 1 && diagnostics.count("missing") >= 1);
    JAGE_CHECK(diagnostics.count("stats.locked-write") == 1 && diagnostics.count("read-only") >= 1);
    jage::ui::Document* native = sc::bindings::ui_document(document);
    JAGE_CHECK(native != nullptr);
    if (native == nullptr) return;
    (void)native->update();
    jage::ui::Element* value = native->find("value");
    jage::ui::Element* edit = native->find("edit");
    jage::ui::Element* locked = native->find("locked");
    jage::ui::Element* present_edit = native->find("present-edit");
    jage::ui::Element* json = native->find("json");
    JAGE_CHECK(value != nullptr && edit != nullptr && locked != nullptr && present_edit != nullptr && json != nullptr);
    JAGE_CHECK(value->text() == "7" && edit->text() == "7" && locked->text() == "11" &&
               present_edit->text() == "3" && json->text() == "fallback");

    value->set_text("unchanged");
    (void)native->update();
    JAGE_CHECK(value->text() == "unchanged");
    world.get<UiBindingProbe>(entity)->value = 12;
    (void)native->update();
    JAGE_CHECK(value->text() == "12" && edit->text() == "12");
    world.get<UiBindingProbe>(entity)->value = 13;
    (void)native->update();
    JAGE_CHECK(value->text() == "13" && edit->text() == "13");

    world.get<UiBindingProbe>(entity)->value = 14;
    world.enter_step();
    (void)native->update();
    JAGE_CHECK(value->text() == "13" && edit->text() == "13");
    JAGE_CHECK(api.ui_document_set_value(document, "stats.value", 11, "15", 2) == 0);
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 14);
    JAGE_CHECK(!sc::bindings::ui_bind_component(document, "step.value", world, entity,
                                                 jage::ecs::type_id<UiBindingProbe>(), "value"));
    world.leave_step();
    (void)native->update();
    JAGE_CHECK(value->text() == "14" && edit->text() == "14");

    jage::core::set_thread_step_depth(1);
    JAGE_CHECK(api.ui_document_set_value(document, "stats.value", 11, "16", 2) == 0);
    JAGE_CHECK(!sc::bindings::ui_bind_component(document, "thread.value", world, entity,
                                                 jage::ecs::type_id<UiBindingProbe>(), "value"));
    jage::core::set_thread_step_depth(0);
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 14);
    JAGE_CHECK(diagnostics.error_count("simulation step") == 4);

    edit->set_text("101");
    native->push_bindings();
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 14);
    const std::size_t issue_warnings = diagnostics.messages().size();
    edit->set_text("wrong");
    native->push_bindings();
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 14);
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->unregistered == 77);
    JAGE_CHECK(diagnostics.messages().size() == issue_warnings);
    JAGE_CHECK(diagnostics.count("document " + std::to_string(document)) >= 3);
    JAGE_CHECK(diagnostics.count("stats.value") >= 1 && diagnostics.count("above the maximum") == 1);

    edit->set_text("19");
    native->push_bindings();
    JAGE_CHECK(world.pending_command_count() == 1);
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 14);
    world.playback();
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->value == 19);
    JAGE_CHECK(world.get_read<UiBindingProbe>(entity)->unregistered == 77);
    (void)native->update();

    present_edit->set_text("9");
    native->push_bindings();
    JAGE_CHECK(world.pending_command_count() == 0);
    JAGE_CHECK(world.get_read<UiPresentationBindingProbe>(entity)->value == 9);

    const std::uint64_t second_document = api.ui_document_create(160, 80);
    const std::string_view second_markup = R"(<UI><Label name="second-value" bind="stats.value"/></UI>)";
    JAGE_CHECK(second_document != 0 && api.ui_document_load(second_document, second_markup.data(),
                                                            static_cast<std::uint32_t>(second_markup.size())) != 0);
    JAGE_CHECK(sc::bindings::ui_bind_component(second_document, "stats.value", world, entity,
                                                jage::ecs::type_id<UiBindingProbe>(), "value"));
    jage::ui::Document* second_native = sc::bindings::ui_document(second_document);
    JAGE_CHECK(second_native != nullptr);
    jage::ui::Element* second_value = second_native != nullptr ? second_native->find("second-value") : nullptr;
    JAGE_CHECK(second_value != nullptr);
    if (second_native == nullptr || second_value == nullptr) return;
    (void)second_native->update();
    JAGE_CHECK(second_value->text() == "19");
    world.get<UiBindingProbe>(entity)->value = 20;
    (void)native->update();
    (void)second_native->update();
    JAGE_CHECK(value->text() == "20" && second_value->text() == "20");
    world.get<UiBindingProbe>(entity)->value = 21;
    (void)native->update();
    (void)second_native->update();
    JAGE_CHECK(value->text() == "21" && second_value->text() == "21");

    world.remove(entity, jage::ecs::type_id<UiBindingProbe>());
    JAGE_CHECK(world.set(entity, UiBindingProbe{22, 23, 88}));
    (void)native->update();
    (void)second_native->update();
    JAGE_CHECK(value->text() == "22" && second_value->text() == "22");

    const auto started = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < 10'000; ++i) (void)native->data_source()->version();
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count();
    std::printf("    unchanged component binding version poll: %.1f ns\n", static_cast<double>(elapsed) / 10'000.0);

    world.remove(entity, jage::ecs::type_id<UiBindingProbe>());
    edit->set_text("23");
    native->push_bindings();
    JAGE_CHECK(!world.has<UiBindingProbe>(entity));
    world.destroy(entity);
    const jage::ecs::Entity reused = world.create<UiBindingProbe>();
    *world.get<UiBindingProbe>(reused) = UiBindingProbe{55, 66, 99};
    JAGE_CHECK(reused.index == entity.index && reused.generation != entity.generation);
    edit->set_text("29");
    native->push_bindings();
    JAGE_CHECK(world.get_read<UiBindingProbe>(reused)->value == 55);

    JAGE_CHECK(sc::bindings::ui_unbind_component(document, "stats.value"));
    (void)native->update();
    JAGE_CHECK(value->text() == "999" && document_data(document).find("json")->find("kept")->as_string() == "fallback");
    api.ui_document_destroy(second_document);
    api.ui_document_destroy(document);

    const std::uint64_t surviving_document = api.ui_document_create(160, 80);
    {
        jage::ecs::World transient;
        const jage::ecs::Entity transient_entity = transient.create<UiBindingProbe>();
        *transient.get<UiBindingProbe>(transient_entity) = UiBindingProbe{31, 0, 0};
        JAGE_CHECK(sc::bindings::ui_bind_component(surviving_document, "value", transient, transient_entity,
                                                   jage::ecs::type_id<UiBindingProbe>(), "value"));
    }
    JAGE_CHECK(api.ui_document_set_value(surviving_document, "value", 5, "47", 2) == 0);
    api.ui_document_destroy(surviving_document);
    sc::bindings::reset();
}

JAGE_TEST(ui_document, an_entity_with_a_ui_document_gets_its_document_in_the_frame_and_at_a_lookup) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    Warnings warnings;
    jage::ecs::World w;
    UiDocument value = hud();
    value.sort_order = 3;
    const jage::ecs::Entity e = hud_entity(w, value);
    const jage::ecs::Entity lost = hud_entity(w, hud(0xDEAD));
    Rig::present(&w);
    Rig::frame();
    Rig::frame();
    const std::string dump = sc::bindings::ui_dump();
    JAGE_CHECK(dump.find("Scene HUD") != std::string::npos);
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(doc != 0 && sc::api().ui_document_sorting_order(doc, 0, 0) == 3);
    const JageUiPanel panel = panel_of(doc);
    std::printf("    scale %g at 1920 x 1080, mode %u\n", static_cast<double>(panel.scale), panel.scale_with_screen);
    JAGE_CHECK(panel.scale_with_screen == JAGE_UI_SCALE_WITH_SCREEN_SIZE && std::fabs(panel.scale - 1.5f) < 1e-6f);
    JAGE_CHECK(sc::bindings::ui_document(doc) != nullptr && sc::bindings::ui_document(doc)->name() == "ui/hud.xml");
    // a markup that does not resolve: no document, one Warning naming the entity over both frames
    JAGE_CHECK(sc::bindings::ui_document_of(w, lost) == 0);
    JAGE_CHECK(warnings.count("does not resolve") == 1 && warnings.count("UiDocument of entity") == 1);
    // a world nothing presents: the lookup alone makes its document
    jage::ecs::World other;
    const jage::ecs::Entity there = hud_entity(other, hud(kFirst));
    const std::uint64_t made = sc::bindings::ui_document_of(other, there);
    JAGE_CHECK(made != 0 && made != doc && sc::bindings::ui_document_of(other, there) == made);
    JAGE_CHECK(sc::bindings::ui_documents().size() == 2);
    // an entity without the component has none
    JAGE_CHECK(sc::bindings::ui_document_of(w, w.create()) == 0);
}

JAGE_TEST(ui_document, a_changed_field_applies_alone_and_a_lost_component_frees_the_document) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    const jage::ecs::Entity second = hud_entity(w, hud(kFirst));
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(doc != 0 && picks(10, 10));
    w.get<UiDocument>(e)->sort_order = 9;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && sc::api().ui_document_sorting_order(doc, 0, 0) == 9);
    w.get<UiDocument>(e)->visible = false;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && !picks(10, 10));
    w.get<UiDocument>(e)->visible = true;
    w.get<UiDocument>(e)->reference_width = 640;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && picks(10, 10) && std::fabs(panel_of(doc).scale - 2.25f) < 1e-4f);  // 3 by width, 1.5 by height, blended linearly at 0.5
    // a changed stylesheet is replaced in the standing document: the same id
    w.get<UiDocument>(e)->stylesheet.id = kWins;
    Rig::frame();
    const std::uint64_t remade = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(remade == doc && sc::api().ui_document_root(doc) != 0);
    // the component removed, the entity disabled, the world destroyed: the id answers 0 and the registry's count fell
    const std::size_t before = sc::bindings::ui_documents().size();
    w.remove(e, jage::ecs::type_id<UiDocument>());
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == 0 && sc::api().ui_document_root(remade) == 0 && sc::bindings::ui_documents().size() == before - 1);
    const std::uint64_t second_doc = sc::bindings::ui_document_of(w, second);
    w.set_enabled(second, false);
    Rig::frame();
    JAGE_CHECK(second_doc != 0 && sc::bindings::ui_document_of(w, second) == 0 && sc::api().ui_document_root(second_doc) == 0 && sc::bindings::ui_documents().size() == before - 2);
    auto gone = std::make_unique<jage::ecs::World>();
    const std::uint64_t gone_doc = sc::bindings::ui_document_of(*gone, hud_entity(*gone, hud()));
    JAGE_CHECK(gone_doc != 0 && sc::bindings::ui_documents().size() == before - 1);
    gone.reset();
    JAGE_CHECK(sc::api().ui_document_root(gone_doc) == 0 && sc::bindings::ui_documents().size() == before - 2);
}

JAGE_TEST(ui_document, two_instances_of_a_prefab_are_two_documents_in_entity_order) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::ecs::World w;
    const jage::ecs::Entity prefab = hud_entity(w, hud());
    const jage::ecs::Entity a = w.instantiate(prefab), b = w.instantiate(prefab);
    w.set_enabled(prefab, false);
    Rig::present(&w);
    // the higher entity asked for first (a system's OnCreate): still on top once the lower one is made
    JAGE_CHECK(sc::bindings::ui_document_of(w, b) != 0);
    Rig::frame();
    const std::uint64_t da = sc::bindings::ui_document_of(w, a), db = sc::bindings::ui_document_of(w, b);
    JAGE_CHECK(da != 0 && db != 0 && da != db && sc::bindings::ui_documents().size() == 2);
    const bool b_higher = b.id() > a.id();
    JAGE_CHECK(b_higher);
    jage::ui::Document* first = sc::bindings::ui_document(da);
    jage::ui::Document* last = sc::bindings::ui_document(db);
    JAGE_CHECK(first != nullptr && last != nullptr);
    if (first == nullptr || last == nullptr) return;
    first->find("box")->set_name("of-a");
    last->find("box")->set_name("of-b");
    Rig::frame();
    std::string name;
    JAGE_CHECK(picks(10, 10, &name));
    std::printf("    on top at equal order: %s\n", name.c_str());
    JAGE_CHECK(name == (b_higher ? "of-b" : "of-a"));
    // the lower entity disabled and enabled again is a new document, and still below
    w.set_enabled(a, false);
    Rig::frame();
    w.set_enabled(a, true);
    Rig::frame();
    const std::uint64_t da_again = sc::bindings::ui_document_of(w, a);
    jage::ui::Document* again = sc::bindings::ui_document(da_again);
    JAGE_CHECK(again != nullptr && da_again != da);
    if (again != nullptr) again->find("box")->set_name("of-a");
    Rig::frame();
    JAGE_CHECK(picks(10, 10, &name) && name == "of-b");
}

JAGE_TEST(ui_document, a_presented_world_change_shows_only_the_presented_worlds_documents) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::ecs::World a, b;
    const jage::ecs::Entity ea = hud_entity(a, hud()), eb = hud_entity(b, hud(kOther));
    std::string name;
    Rig::present(&a);
    Rig::frame();
    const std::uint64_t da = sc::bindings::ui_document_of(a, ea);
    JAGE_CHECK(da != 0 && picks(10, 10, &name) && name == "box");
    Rig::present(&b);
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(b, eb) != 0 && !picks(10, 10) && picks(760, 10, &name) && name == "other-box");
    JAGE_CHECK(sc::bindings::ui_document_of(a, ea) == da);  // kept, hidden
    Rig::present(&a);
    Rig::frame();
    JAGE_CHECK(picks(10, 10, &name) && name == "box" && !picks(760, 10));
    // a lookup in a world the screen does not show makes its document hidden
    jage::ecs::World c;
    const jage::ecs::Entity ec = hud_entity(c, hud(kFirst));
    JAGE_CHECK(sc::bindings::ui_document_of(c, ec) != 0);
    Rig::frame();
    JAGE_CHECK(!picks(1360, 760));
    Rig::present(&c);
    Rig::frame();
    JAGE_CHECK(picks(1360, 760, &name) && name == "first" && !picks(10, 10));
}

JAGE_TEST(ui_document, a_markup_names_its_sheet_and_each_issue_is_reported_once) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    Warnings warnings;
    jage::ecs::World w;
    UiDocument value;
    value.markup.id = kNamed;
    const jage::ecs::Entity e = hud_entity(w, value);
    Rig::present(&w);
    Rig::frame();
    Rig::frame();
    jage::ui::Document* d = sc::bindings::ui_document(sc::bindings::ui_document_of(w, e));
    const jage::ui::Element* named = d != nullptr ? d->find("named") : nullptr;
    std::printf("    named %g x %g\n", named != nullptr ? static_cast<double>(named->box().rect.width) : -1.0, named != nullptr ? static_cast<double>(named->box().rect.height) : -1.0);
    JAGE_CHECK(named != nullptr && std::fabs(named->box().rect.width - 30) <= 1.5f);  // the sheet the markup names
    for (const std::string& m : warnings.messages()) std::printf("    warning: %s\n", m.c_str());
    JAGE_CHECK(warnings.count("missing.uss") == 1);
    const auto info = sc::bindings::ui_documents();
    JAGE_CHECK(info.size() == 1 && info[0].issues == 1);
}

JAGE_TEST(ui_document, an_unset_markup_makes_no_document_and_says_nothing) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    Warnings warnings;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, UiDocument{});
    Rig::present(&w);
    const std::uint64_t before = sc::api().ui_document_create(0, 0);
    for (int i = 0; i < 3; ++i) Rig::frame();
    const std::uint64_t after = sc::api().ui_document_create(0, 0);
    sc::api().ui_document_destroy(before);
    sc::api().ui_document_destroy(after);
    std::printf("    ids %llu then %llu\n", static_cast<unsigned long long>(before), static_cast<unsigned long long>(after));
    JAGE_CHECK(after == before + 1 && sc::bindings::ui_document_of(w, e) == 0 && warnings.count("UiDocument") == 0);
}

JAGE_TEST(ui_document, the_panel_settings_file_gives_scale_order_theme_and_target) {
    Rig rig(64, 64);
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    Warnings warnings;
    const std::uint64_t target = sc::api().render_texture_create("ui-target", 9, 32, 32);
    char id[24];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(target));
    JAGE_CHECK(target != 0 && p::write_text(p::join(rig.dir.path(), "assets/ui/target.panel.json"), std::string(R"({"format":"jage-panel-settings","version":1,"target_texture":")") + id + "\"}"));
    jage::ecs::World w;
    UiDocument with_file;
    with_file.markup.id = kBg;
    with_file.panel_settings.id = kPanel;
    with_file.sort_order = 1;  // not read: the file's order wins
    with_file.stylesheet.id = kWins;
    const jage::ecs::Entity e = hud_entity(w, with_file);
    UiDocument bad = with_file;
    bad.panel_settings.id = kBadPanel;
    const jage::ecs::Entity e_bad = hud_entity(w, bad);
    UiDocument to_texture = with_file;
    to_texture.panel_settings.id = kTargetPanel;
    const jage::ecs::Entity e_target = hud_entity(w, to_texture);
    Rig::present(&w);
    Rig::frame();
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const JageUiPanel panel = panel_of(doc);
    std::printf("    scale %g, order %d, mode %u\n", static_cast<double>(panel.scale), sc::api().ui_document_sorting_order(doc, 0, 0), panel.scale_with_screen);
    // the numbers PanelSettings.FromAsset gives the same file in services.ui (sort 7, scale 0.40 on 64 x 64)
    JAGE_CHECK(doc != 0 && sc::api().ui_document_sorting_order(doc, 0, 0) == 7 && std::fabs(panel.scale - 0.4f) < 1e-6f && panel.scale_with_screen == JAGE_UI_SCALE_WITH_SCREEN_SHRINK);
    jage::ui::Document* d = sc::bindings::ui_document(doc);
    const jage::ui::Element* bg = d != nullptr ? d->find("bg") : nullptr;
    JAGE_CHECK(bg != nullptr && std::fabs(bg->box().rect.width - 64) <= 1.5f);  // the theme's 64 units, on the 0.4 pixel grid
    JAGE_CHECK(bg != nullptr && std::fabs(bg->box().rect.height - 32) <= 1.5f);  // the component's sheet wins over the theme
    JAGE_CHECK(panel_of(sc::bindings::ui_document_of(w, e_target)).target_texture == target);
    JAGE_CHECK(sc::bindings::ui_document_of(w, e_bad) != 0);
    for (const std::string& m : warnings.messages()) std::printf("    warning: %s\n", m.c_str());
    JAGE_CHECK(warnings.count("ui/bad_panel.json") == 1 && warnings.count("ui/panel.json") == 0 && warnings.messages().size() == 1);
}

JAGE_TEST(ui_document, a_script_gets_the_scenes_document_in_on_create_and_a_unit_release_leaves_it) {
    if (!jage::test::require_csharp()) return;
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = hud_entity(w, hud());
    std::uint64_t doc = 0;
    {
        sc::ScriptHost host(w, sim);
        const bool loaded = host.load_assembly(sc::find_script_file("ServicesFixture.dll"), error);
        if (!loaded) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(loaded);
        if (!loaded) return;
        // the system's OnCreate ran in the load, before any services frame, and wrote what it got into the document's data
        doc = sc::bindings::ui_document_of(w, e);
        char* text = nullptr;
        const std::uint32_t n = sc::api().ui_document_data_snapshot(doc, &text);
        j::Value data;
        j::ParseError pe;
        const bool parsed = text != nullptr && j::parse(std::string_view(text, n), data, pe);
        sc::api().memory_free(text);
        std::printf("    OnCreate wrote %s\n", parsed ? j::write_line(data).c_str() : "nothing");
        JAGE_CHECK(parsed && data.find("valid") != nullptr && data.find("valid")->as_bool() && data.find("entity")->as_bool() && data.find("same")->as_bool());
        JAGE_CHECK(parsed && data.find("bytes") != nullptr && data.find("bytes")->as_int() == 0);
        // a reload: the old code's click handler went with it, the new code's runs once
        const std::string first_load = parsed && data.find("load") != nullptr ? data.find("load")->as_string() : std::string();
        JAGE_CHECK(host.reload(host.units()[0].id, error));
        JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc);
        const j::Value reloaded = document_data(doc);
        const std::string second_load = reloaded.find("load") != nullptr ? reloaded.find("load")->as_string() : std::string();
        JAGE_CHECK(!second_load.empty() && second_load != first_load);
        Rig::frame();  // the fresh tree's layout
        for (const std::uint32_t kind : {JAGE_UI_POINTER_DOWN, JAGE_UI_POINTER_UP}) {
            JageUiEvent ev{};
            ev.kind = kind;
            ev.panel_x = 650;
            ev.panel_y = 420;
            ev.clicks = 1;
            sc::api().ui_document_pointer(doc, &ev);
        }
        Rig::frame();
        const j::Value clicked = document_data(doc);
        const j::Value* list = clicked.find("clicked");
        std::printf("    clicked by %s\n", list != nullptr ? j::write_line(*list).c_str() : "nothing");
        JAGE_CHECK(list != nullptr && list->type() == j::Type::Array && list->as_array().size() == 1 && list->as_array()[0].as_string() == second_load);
        JAGE_CHECK(host.unload(host.units()[0].id, error));
    }
    // the unit's release left the native document standing
    JAGE_CHECK(doc != 0 && sc::api().ui_document_root(doc) != 0 && sc::bindings::ui_document_of(w, e) == doc);
    Warnings warnings;
    std::string out;
    {
        const jage::test::TempDir out_dir("services-out-UiSceneDocument");
        out = out_dir.child("out");
        JageSim* s = sc::bind(sim);
        char hex_text[64];
        std::snprintf(hex_text, sizeof hex_text, "%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(sc::handle(w))));
        std::string argument = hex_text;
        argument += '\0';
        std::snprintf(hex_text, sizeof hex_text, "%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(s)));
        argument += hex_text;
        argument += '\0';
        argument += out;
        std::int32_t result = -1;
        const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "UiSceneDocument", argument, result, error);
        sc::unbind(s);
        std::string text;
        JAGE_CHECK(called && result == 0 && p::read_text(out, text));
        std::printf("    %s", text.c_str());
        JAGE_CHECK(text.find("found=True\n") != std::string::npos && text.find("label=Scene HUD\n") != std::string::npos);
        JAGE_CHECK(text.find("standing=True\n") != std::string::npos && text.find("removed_stands=True\n") != std::string::npos);
        // the C# readers answer through the native ones
        JAGE_CHECK(text.find("panel=PackPanel 7 ScaleWithScreenSize Shrink 160x80 1 1 1\n") != std::string::npos);
        JAGE_CHECK(text.find("resolved=.a { background-image: url(\"asset:ui/bg.png\"); }\n") != std::string::npos);
    }
    JAGE_CHECK(warnings.count("is refused") == 1 && sc::api().ui_document_root(doc) != 0);
}

JAGE_TEST(ui_document, a_scene_prompt_binds_without_a_lookup_once_its_map_arrives_and_after_a_markup_change) {
    if (!jage::test::require_csharp()) return;
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    Warnings warnings;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    UiDocument value;
    value.markup.id = kPrompt;
    value.sort_order = 5;  // the fixture game's SvPromptMap registers the map SvPrompts on its second update; no code asks for the document
    const jage::ecs::Entity e = hud_entity(w, value);
    Rig::present(&w);
    sc::ScriptHost host(w, sim);
    const bool loaded = host.load_assembly(sc::find_script_file("ServicesFixture.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    script_frame(host, sim);
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const std::string unbound = attribute_of(doc, "#prompt", "glyph-keyboard");
    for (int i = 0; i < 3; ++i) script_frame(host, sim);
    const std::string bound = attribute_of(doc, "#prompt", "glyph-keyboard");
    std::printf("    before the map: '%s', after: '%s'\n", unbound.c_str(), bound.c_str());
    JAGE_CHECK(unbound.empty() && !bound.empty() && bound != "missing");
    // the markup changed on the standing document: its new prompt binds too
    w.get<UiDocument>(e)->markup.id = kPrompt2;
    script_frame(host, sim);
    script_frame(host, sim);
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc);
    const std::string rebound = attribute_of(doc, "#prompt2", "glyph-keyboard");
    std::printf("    after the markup change: '%s'\n", rebound.c_str());
    JAGE_CHECK(!rebound.empty() && rebound != "missing");
    for (const std::string& m : warnings.messages()) if (m.find("InputPrompt") != std::string::npos) std::printf("    warning: %s\n", m.c_str());
    JAGE_CHECK(warnings.count("not found") == 0);
    JAGE_CHECK(host.unload(host.units()[0].id, error));
}

namespace {

// hot reload on for one test (manual 13, "Hot reload")
struct Looking {
    Looking() { sc::bindings::set_ui_hot_reload(true); }
    ~Looking() { sc::bindings::set_ui_hot_reload(false); }
    Looking(const Looking&) = delete;
    Looking& operator=(const Looking&) = delete;
};

void pause_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// frames a few milliseconds apart until `done` holds, so the 0.25 s look comes round; false only where a hang would end it
bool frames_until(const std::function<bool()>& done, const std::function<void()>& frame = &Rig::frame) {
    for (const jage::test::HangDeadline deadline(10.0); deadline.open();) {
        if (done()) return true;
        frame();
        pause_ms(4);
    }
    return done();
}

// frames for about `ms` of wall time, through at least two looks
void frames_for(int ms, const std::function<void()>& frame = &Rig::frame) {
    for (int waited = 0; waited < ms; waited += 5) {
        frame();
        pause_ms(5);
    }
}

bool put(const Rig& rig, std::string_view rel, std::string_view text) { return p::write_text(p::join(rig.dir.path(), rel), text); }

// a layout size on the panel's pixel grid (1.5 pixels per unit at 1920 x 1080)
bool near(float a, float b) { return std::fabs(a - b) < 1.0f; }

float width_of(std::uint64_t doc, std::string_view name) {
    jage::ui::Document* d = sc::bindings::ui_document(doc);
    const jage::ui::Element* el = d != nullptr ? d->find(name) : nullptr;
    return el != nullptr ? el->box().rect.width : -1.0f;
}

std::size_t sheets_named(std::uint64_t doc, std::string_view name) {
    const jage::ui::Document* d = sc::bindings::ui_document(doc);
    if (d == nullptr) return 0;
    std::size_t n = 0;
    for (const jage::ui::Stylesheet& sheet : d->stylesheets()) n += sheet.name() == name ? 1 : 0;
    return n;
}

std::string last_sheet(std::uint64_t doc) {
    const jage::ui::Document* d = sc::bindings::ui_document(doc);
    return d != nullptr && !d->stylesheets().empty() ? std::string(d->stylesheets().back().name()) : std::string();
}

std::uint32_t reloads_of(std::uint64_t doc) {
    for (const sc::bindings::UiDocumentInfo& info : sc::bindings::ui_documents())
        if (info.document == doc) return info.reloads;
    return 0;
}

}  // namespace

JAGE_TEST(ui_hot_reload, a_saved_stylesheet_restyles_in_place_and_keeps_the_elements) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    jage::ui::Document* d = sc::bindings::ui_document(doc);
    JAGE_CHECK(d != nullptr && width_of(doc, "box") == 200);
    if (d == nullptr) return;
    jage::ui::Element* box = d->find("box");
    jage::ui::Element* press = d->find("press");
    d->focus(press);
    JAGE_CHECK(put(rig, "assets/ui/hud.uss", ".box { position: absolute; left: 0px; top: 0px; width: 300px; height: 100px; background-color: #0000ff; }\n"));
    JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == 300; }));
    std::printf("    box %g wide after the save, %u reloads\n", static_cast<double>(width_of(doc, "box")), reloads_of(doc));
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && d->find("box") == box && d->focused() == press && reloads_of(doc) == 1);
    // the component's stylesheet another: the same document, the old sheet gone, the new one last and watched from now on
    w.get<UiDocument>(e)->stylesheet.id = kWins;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && d->find("box") == box && sheets_named(doc, "ui/hud.uss") == 0 && last_sheet(doc) == "ui/wins.uss");
    JAGE_CHECK(put(rig, "assets/ui/wins.uss", ".box { position: absolute; width: 50px; height: 10px; }\n"));
    JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == 50; }));
    // the stylesheet taken away: the document stands without it
    w.get<UiDocument>(e)->stylesheet.id = 0;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && sheets_named(doc, "ui/wins.uss") == 0 && width_of(doc, "box") != 50);
}

JAGE_TEST(ui_hot_reload, a_saved_markup_rebuilds_the_tree_and_one_that_does_not_parse_keeps_the_last_tree) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    Warnings warnings;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    UiDocument named;
    named.markup.id = kNamed;
    named.sort_order = 1;
    const jage::ecs::Entity e_named = hud_entity(w, named);
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e), doc_named = sc::bindings::ui_document_of(w, e_named);
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", R"(<UI><VisualElement name="box" class="box"/><Label name="title" text="Saved HUD"/></UI>)"));
    JAGE_CHECK(frames_until([] { return sc::bindings::ui_dump().find("Saved HUD") != std::string::npos; }));
    // the same document; the component's sheet still styles the new tree and stays last
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && width_of(doc, "box") == 200 && last_sheet(doc) == "ui/hud.uss");
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", "<UI>\n<Label name=\"title\" text=\"Broken HUD\">\n</UI>"));
    JAGE_CHECK(frames_until([&] { return warnings.count("ui/hud.xml:") >= 1; }));
    for (const std::string& m : warnings.messages()) std::printf("    warning: %s\n", m.c_str());
    const std::string dump = sc::bindings::ui_dump();
    JAGE_CHECK(dump.find("Saved HUD") != std::string::npos && dump.find("Broken HUD") == std::string::npos && width_of(doc, "box") == 200);
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", R"(<UI><VisualElement name="box" class="box"/><Label name="title" text="Fixed HUD"/></UI>)"));
    JAGE_CHECK(frames_until([] { return sc::bindings::ui_dump().find("Fixed HUD") != std::string::npos; }));
    // a sheet the markup names, saved: in place, once
    JAGE_CHECK(put(rig, "assets/ui/named.uss", ".named { position: absolute; left: 0px; top: 0px; width: 60px; height: 20px; }\n"));
    JAGE_CHECK(frames_until([&] { return width_of(doc_named, "named") == 60; }));
    JAGE_CHECK(sheets_named(doc_named, "named.uss") == 1);
    // the markup and its sheet saved together: one sheet of that name, the new rules
    JAGE_CHECK(put(rig, "assets/ui/named.uss", ".named { position: absolute; left: 0px; top: 0px; width: 70px; height: 20px; }\n"));
    JAGE_CHECK(put(rig, "assets/ui/named.xml", R"(<UI><Style src="named.uss"/><VisualElement name="renamed" class="named"/></UI>)"));
    JAGE_CHECK(frames_until([&] { return width_of(doc_named, "renamed") == 70; }));
    JAGE_CHECK(sheets_named(doc_named, "named.uss") == 1 && sc::bindings::ui_document_of(w, e_named) == doc_named);
}

JAGE_TEST(ui_hot_reload, a_save_by_rename_and_two_saves_in_one_timestamp_are_both_seen) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    Warnings warnings;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const std::string sheet = p::join(rig.dir.path(), "assets/ui/hud.uss");
    const auto text = [](int width) { return ".box { position: absolute; width: " + std::to_string(width) + "px; height: 100px; }\n"; };
    // briefly absent, as a save by rename leaves it: the document stays and nothing is said
    JAGE_CHECK(p::remove_file(sheet));
    frames_for(600);
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && width_of(doc, "box") == 200 && warnings.count("missing") == 0);
    const std::string temp = p::temp_sibling(sheet);
    JAGE_CHECK(p::write_text(temp, text(210)) && p::rename(temp, sheet));
    JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == 210; }));
    // two saves of one size inside one timestamp: the content tells them apart, also when the second is looked at after two seconds
    p::FileInfo info;
    for (int pass = 0;; ++pass) {
        const int width = 220 + 2 * (pass % 4);
        const jage::core::Nanoseconds start = jage::core::now();
        JAGE_CHECK(p::write_text(sheet, text(width)) && p::stat(sheet, info));
        JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == static_cast<float>(width); }));
        if (jage::core::now() - start < 1'000'000'000 || pass == 20) break;  // a loaded machine took the first save late: again
    }
    JAGE_CHECK(p::write_text(sheet, text(230)) && p::set_modified_time(sheet, info.modified_ns));
    p::FileInfo again;
    JAGE_CHECK(p::stat(sheet, again) && again.modified_ns == info.modified_ns && again.size == info.size);
    pause_ms(2100);
    JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == 230; }));
    // gone for two seconds: one Warning, the document keeps what it shows
    JAGE_CHECK(p::remove_file(sheet));
    JAGE_CHECK(frames_until([&] { return warnings.count("missing or empty for two seconds") >= 1; }));
    frames_for(600);
    for (const std::string& m : warnings.messages()) std::printf("    warning: %s\n", m.c_str());
    JAGE_CHECK(warnings.count("missing or empty for two seconds") == 1 && width_of(doc, "box") == 230 && sc::bindings::ui_document_of(w, e) == doc);
}

JAGE_TEST(ui_hot_reload, a_panel_settings_edit_rescales_the_standing_document) {
    Rig rig(64, 64);
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    Warnings warnings;
    jage::ecs::World w;
    UiDocument value;
    value.markup.id = kBg;
    value.panel_settings.id = kPanel;
    const jage::ecs::Entity e = hud_entity(w, value);
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(doc != 0 && std::fabs(panel_of(doc).scale - 0.4f) < 1e-6f && sc::api().ui_document_sorting_order(doc, 0, 0) == 7);
    // the file saved with another reference size and order: the standing document takes them
    JAGE_CHECK(put(rig, "assets/ui/panel.json", R"({"format":"jage-panel-settings","version":1,"name":"PackPanel","theme":"0000000000002576",)"
                                                R"("scale_mode":"scale-with-screen-size","scale":1.0,"reference_resolution":[320,160],"screen_match_mode":"shrink","match":1.0,"sort_order":9.0})"));
    JAGE_CHECK(frames_until([&] { return std::fabs(panel_of(doc).scale - 0.2f) < 1e-6f; }));
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && sc::api().ui_document_sorting_order(doc, 0, 0) == 9);
    // the theme's sheet saved: replaced in place
    const float before = width_of(doc, "bg");
    JAGE_CHECK(put(rig, "assets/ui/panel.uss", ".panel-bg { position: absolute; left: 0px; top: 0px; width: 128px; height: 64px; }\n"));
    JAGE_CHECK(frames_until([&] { return width_of(doc, "bg") > before + 1; }));
    JAGE_CHECK(sheets_named(doc, "ui/panel.uss") == 1);
    // a file that does not read: the panel stays, one Warning names it
    JAGE_CHECK(put(rig, "assets/ui/panel.json", "{\"format\": \"jage-panel-settings\",\n\"version\": 1,\n\"scale\": }"));
    JAGE_CHECK(frames_until([&] { return warnings.count("keeps its panel") >= 1; }));
    for (const std::string& m : warnings.messages()) std::printf("    warning: %s\n", m.c_str());
    JAGE_CHECK(std::fabs(panel_of(doc).scale - 0.2f) < 1e-6f && warnings.count("ui/panel.json") == 1);
    // the theme file saved with another sheet and theme sounds: the panel's theme follows both
    JAGE_CHECK(put(rig, "assets/ui/panel.json", R"({"format":"jage-panel-settings","version":1,"name":"PackPanel","theme":"0000000000002576",)"
                                                R"("scale_mode":"scale-with-screen-size","scale":1.0,"reference_resolution":[320,160],"screen_match_mode":"shrink","match":1.0,"sort_order":9.0})"));
    JAGE_CHECK(put(rig, "assets/ui/theme.json", R"({"format":"jage-ui-theme","version":1,"stylesheets":["ui/wins.uss"],"sounds":{"focus":"ui/focus.wav","press":"ui/press.wav","confirm":"ui/confirm.wav","cancel":"ui/cancel.wav"}})"));
    JAGE_CHECK(frames_until([&] { return sheets_named(doc, "ui/wins.uss") == 1; }));
    JAGE_CHECK(sheets_named(doc, "ui/panel.uss") == 0);
    if (const jage::ui::Document* live = sc::bindings::ui_document(doc)) {
        JAGE_CHECK(live->sound_for(live->root(), jage::ui::UiSoundEvent::Focus) == "ui/focus.wav" &&
                   live->sound_for(live->root(), jage::ui::UiSoundEvent::Press) == "ui/press.wav" &&
                   live->sound_for(live->root(), jage::ui::UiSoundEvent::Confirm) == "ui/confirm.wav" &&
                   live->sound_for(live->root(), jage::ui::UiSoundEvent::Cancel) == "ui/cancel.wav");
    } else JAGE_CHECK(false);
    // an unknown key in theme sounds warns and clears sounds while keeping the theme's stylesheets
    const std::size_t warn_before = warnings.count("unknown event");
    JAGE_CHECK(put(rig, "assets/ui/theme.json", R"({"format":"jage-ui-theme","version":1,"stylesheets":["ui/wins.uss"],"sounds":{"bogus":"ui/bad.wav"}})"));
    JAGE_CHECK(frames_until([&] { return warnings.count("unknown event") > warn_before; }));
    JAGE_CHECK(sheets_named(doc, "ui/wins.uss") == 1);
    if (const jage::ui::Document* live = sc::bindings::ui_document(doc)) {
        JAGE_CHECK(live->sound_for(live->root(), jage::ui::UiSoundEvent::Confirm).empty());
    } else JAGE_CHECK(false);
    // another panel settings file on the component: the same document, the old theme's sheet and theme sounds gone
    w.get<UiDocument>(e)->panel_settings.id = kTargetPanel;
    Rig::frame();
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc && sheets_named(doc, "ui/wins.uss") == 0);
    if (const jage::ui::Document* live = sc::bindings::ui_document(doc)) {
        JAGE_CHECK(live->sound_for(live->root(), jage::ui::UiSoundEvent::Confirm).empty());
    } else JAGE_CHECK(false);
    // programmatic Panel swap replaces theme#sounds in place and clears it when empty
    const JageApi& api = sc::api();
    const std::string_view sheet_name = "theme#sounds";
    const std::string_view s1 = ":root { sound-confirm: \"ui/one.wav\"; }";
    const std::string_view s2 = ":root { sound-confirm: \"ui/two.wav\"; }";
    JAGE_CHECK(api.ui_document_add_style(doc, s1.data(), static_cast<std::uint32_t>(s1.size()), sheet_name.data(), static_cast<std::uint32_t>(sheet_name.size())) != 0);
    JAGE_CHECK(api.ui_document_add_style(doc, s2.data(), static_cast<std::uint32_t>(s2.size()), sheet_name.data(), static_cast<std::uint32_t>(sheet_name.size())) != 0);
    Rig::frame();
    if (const jage::ui::Document* live = sc::bindings::ui_document(doc)) {
        JAGE_CHECK(sheets_named(doc, "theme#sounds") == 1 && live->sound_for(live->root(), jage::ui::UiSoundEvent::Confirm) == "ui/two.wav");
    } else JAGE_CHECK(false);
    JAGE_CHECK(api.ui_document_add_style(doc, "", 0, sheet_name.data(), static_cast<std::uint32_t>(sheet_name.size())) != 0);
    Rig::frame();
    if (const jage::ui::Document* live = sc::bindings::ui_document(doc)) {
        JAGE_CHECK(sheets_named(doc, "theme#sounds") == 0 && live->sound_for(live->root(), jage::ui::UiSoundEvent::Confirm).empty());
    } else JAGE_CHECK(false);
}

JAGE_TEST(ui_hot_reload, saved_terms_reach_the_documents_that_follow_the_projects_localisation) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    const auto terms = [&](std::string_view title) {
        jage::text::LocalizationSource src;
        src.base_language = "en";
        (void)src.add_language("en", "English");
        (void)src.define("hud/title");
        src.table("en")->entry("hud/title").value = std::string(title);
        std::string error;
        return src.save(p::join(rig.dir.path(), "localization"), error);
    };
    JAGE_CHECK(terms("Title one") && put(rig, "assets/ui/first.xml", R"(<UI><Label name="first" loc="hud/title"/></UI>)"));
    sc::bindings::bind_project(rig.dir.path());
    sc::bindings::bind_assets(rig.db.get());
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud(kFirst));
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(frames_until([] { return sc::bindings::ui_dump().find("Title one") != std::string::npos; }));
    JAGE_CHECK(terms("Title two"));
    JAGE_CHECK(frames_until([] { return sc::bindings::ui_dump().find("Title two") != std::string::npos; }));
    // a terms file that does not load: the last terms stay, one Warning says so
    Warnings warnings;
    JAGE_CHECK(put(rig, "localization/source.json", "{\"base_language\": "));
    JAGE_CHECK(frames_until([&] { return warnings.count("keep their last state") >= 1; }));
    frames_for(300);
    JAGE_CHECK(sc::bindings::ui_dump().find("Title two") != std::string::npos && sc::bindings::ui_dump().find("hud/title") == std::string::npos);
    JAGE_CHECK(terms("Title three"));
    JAGE_CHECK(frames_until([] { return sc::bindings::ui_dump().find("Title three") != std::string::npos; }));
    JAGE_CHECK(sc::bindings::ui_document_of(w, e) == doc);
}

// Bug: with one name in localization/ that could not be looked at, no terms of any folder in it were read, and the game showed its keys.
JAGE_TEST(ui_hot_reload, the_terms_that_were_read_are_shown_when_their_folder_does_not_list_to_its_end) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::text::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    (void)src.define("hud/title");
    src.table("en")->entry("hud/title").value = "Title one";
    std::string error;
    JAGE_CHECK(src.save(p::join(rig.dir.path(), "localization/game"), error) && put(rig, "localization/stray.txt", "x"));
    JAGE_CHECK(put(rig, "assets/ui/first.xml", R"(<UI><Label name="first" loc="hud/title"/></UI>)"));
    p::detail::set_look_fault([](std::string_view path) { return path.ends_with("/localization/stray.txt"); });
    sc::bindings::bind_project(rig.dir.path());
    sc::bindings::bind_assets(rig.db.get());
    jage::ecs::World w;
    (void)hud_entity(w, hud(kFirst));
    Rig::present(&w);
    Rig::frame();
    const bool shown = frames_until([] { return sc::bindings::ui_dump().find("Title one") != std::string::npos; });
    p::detail::set_look_fault(nullptr);
    JAGE_CHECK(shown && sc::bindings::ui_dump().find("hud/title") == std::string::npos);
}

JAGE_TEST(ui_hot_reload, no_frame_stands_for_a_look_at_files_that_answer_late) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::jobs::start(4);
    const jage::core::Nanoseconds from = jage::core::now();
    // Both directory readers ask the listing hook from the second entry on.
    JAGE_CHECK(p::create_directories(p::join(rig.dir.path(), "localization")) &&
               put(rig, "localization/one.txt", "x") && put(rig, "localization/two.txt", "y"));
    const Looking looking;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    static std::atomic<int> asked{0}, stands{0};
    asked = 0;
    p::detail::set_listing_fault([](std::string_view folder) {
        if (folder.ends_with("/localization")) {
            stands = ++asked;
            pause_ms(400);
            stands = 0;
        }
        return false;
    });
    int beside = 0;  // whole frames while one listing stood
    const auto frame = [&beside] {
        const int before = stands.load();
        Rig::frame();
        beside += before != 0 && stands.load() == before ? 1 : 0;
    };
    frame();
    JAGE_CHECK(frames_until([] { return asked > 0 || sc::bindings::ui_look_state() != sc::bindings::UiLookState::Out; }, frame));
    if (asked > 0) {
        const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
        JAGE_CHECK(put(rig, "assets/ui/hud.uss", ".box { position: absolute; width: 300px; height: 100px; }\n"));
        JAGE_CHECK(frames_until([doc] { return near(width_of(doc, "box"), 300); }, frame));
    }
    p::detail::set_listing_fault(nullptr);
    std::uint32_t here = ~0u;  // the first thread that records has the number 0
    const auto shot = jage::core::capture();
    for (const auto& z : shot.zones) if (z.start >= from && z.name == "ui.documents.sync") here = z.thread;
    std::size_t on_frame = 0;
    for (const auto& z : shot.zones) on_frame += z.start >= from && z.name == "ui.documents.look" && z.thread == here ? 1 : 0;
    jage::jobs::stop();
    std::printf("    %d late listings, %d frames beside them, %zu looks on the frame's thread\n", asked.load(), beside, on_frame);
    JAGE_CHECK(asked > 0 && here != ~0u);
    JAGE_CHECK(beside > 0 && on_frame == 0);
}

// Bug: a file system's clock runs in steps, so a save right behind the read could carry a time from before it and never showed.
JAGE_TEST(ui_hot_reload, a_save_whose_time_reads_as_before_the_documents_read_is_taken) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::jobs::start(4);
    JAGE_CHECK(p::create_directories(p::join(rig.dir.path(), "localization")) &&
               put(rig, "localization/one.txt", "x") && put(rig, "localization/two.txt", "y"));
    const Looking looking;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    // the first look stands in the terms' folder, so the sheet below is saved before a look asked for its time
    static std::atomic<bool> held{false};
    held = true;
    p::detail::set_listing_fault([](std::string_view folder) {
        if (folder.ends_with("/localization"))
            for (const jage::test::HangDeadline deadline(30.0); held.load() && deadline.open();) pause_ms(1);
        return false;
    });
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(sc::bindings::ui_look_state() == sc::bindings::UiLookState::Out && width_of(doc, "box") == 200);
    const std::int64_t before = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    w.get<UiDocument>(e)->stylesheet.id = kWins;
    Rig::frame();
    const std::string sheet = p::join(rig.dir.path(), "assets/ui/wins.uss");
    JAGE_CHECK(put(rig, "assets/ui/wins.uss", ".box { position: absolute; width: 300px; height: 100px; }\n") && p::set_modified_time(sheet, before));
    JAGE_CHECK(sc::bindings::ui_look_state() == sc::bindings::UiLookState::Out);
    held = false;
    const bool taken = frames_until([doc] { return near(width_of(doc, "box"), 300); });
    frames_for(600);
    p::detail::set_listing_fault(nullptr);
    jage::jobs::stop();
    std::printf("    box %g wide, %u reloads\n", static_cast<double>(width_of(doc, "box")), reloads_of(doc));
    JAGE_CHECK(taken && reloads_of(doc) == 1);  // the files nobody saved count as what the document read
}

JAGE_TEST(ui_hot_reload, a_run_that_does_not_look_and_a_built_project_never_reload) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(put(rig, "assets/ui/hud.uss", ".box { position: absolute; width: 300px; height: 100px; }\n"));
    frames_for(600);
    JAGE_CHECK(width_of(doc, "box") == 200 && reloads_of(doc) == 0);
    const Looking looking;
    sc::bindings::bind_built_version("1.0.0");
    frames_for(600);
    JAGE_CHECK(width_of(doc, "box") == 200 && reloads_of(doc) == 0);
}

JAGE_TEST(ui_hot_reload, a_markup_that_swaps_its_style_src_drops_the_old_sheet) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    jage::ecs::World w;
    UiDocument value;
    value.markup.id = kNamed;
    const jage::ecs::Entity e = hud_entity(w, value);
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const auto height_of = [&](std::string_view name) {
        jage::ui::Document* d = sc::bindings::ui_document(doc);
        const jage::ui::Element* el = d != nullptr ? d->find(name) : nullptr;
        return el != nullptr ? el->box().rect.height : -1.0f;
    };
    JAGE_CHECK(height_of("named") == 20 && sheets_named(doc, "named.uss") == 1);
    // the saved markup names another sheet: the old one's height no longer applies, and it is no longer watched
    JAGE_CHECK(put(rig, "assets/ui/swap.uss", ".named { position: absolute; left: 0px; top: 0px; width: 45px; }\n"));
    JAGE_CHECK(put(rig, "assets/ui/named.xml", R"(<UI><Style src="swap.uss"/><VisualElement name="named" class="named"/></UI>)"));
    JAGE_CHECK(frames_until([&] { return near(width_of(doc, "named"), 45); }));
    std::printf("    after the swap: height %g, named.uss sheets %zu\n", static_cast<double>(height_of("named")), sheets_named(doc, "named.uss"));
    JAGE_CHECK(sheets_named(doc, "named.uss") == 0 && height_of("named") != 20);
    JAGE_CHECK(put(rig, "assets/ui/named.uss", ".named { position: absolute; width: 99px; height: 20px; }\n"));
    frames_for(600);
    JAGE_CHECK(near(width_of(doc, "named"), 45) && sheets_named(doc, "named.uss") == 0 && reloads_of(doc) == 1);
}

JAGE_TEST(ui_hot_reload, a_sheet_that_was_missing_is_taken_when_it_comes) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    Warnings warnings;
    jage::ecs::World w;
    UiDocument value;
    value.markup.id = kNamed;  // names named.uss and missing.uss
    value.stylesheet.id = kWins;
    const jage::ecs::Entity e = hud_entity(w, value);
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    frames_for(600);
    JAGE_CHECK(warnings.count("missing or empty") == 0);  // a file that never was is not reported as gone
    JAGE_CHECK(put(rig, "assets/ui/missing.uss", ".named { width: 77px; }\n"));
    JAGE_CHECK(frames_until([&] { return near(width_of(doc, "named"), 77); }));
    JAGE_CHECK(sheets_named(doc, "missing.uss") == 1 && last_sheet(doc) == "ui/wins.uss" && sc::bindings::ui_document_of(w, e) == doc);
}

// false when the machine held a write and its frame 50 ms apart, so the file had settled and the pass says nothing
static bool settling_pass() {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return true;
    const Looking looking;
    jage::ecs::World w;
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    Rig::frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const std::string sheet = p::join(rig.dir.path(), "assets/ui/hud.uss");
    // an editor still writing: the file's time moves on every few milliseconds, and its first part parses on its own
    JAGE_CHECK(p::write_text(sheet, ".box { position: absolute; width: 260px; height: 100px; }\n"));
    std::chrono::steady_clock::duration longest{};
    for (int waited = 0; waited < 600; waited += 5) {
        const auto written = std::chrono::steady_clock::now();
        (void)p::touch_modified_time(sheet);
        Rig::frame();
        longest = std::max(longest, std::chrono::steady_clock::now() - written);
        pause_ms(5);
    }
    const bool kept = width_of(doc, "box") == 200 && reloads_of(doc) == 0;
    if (!kept && longest >= std::chrono::milliseconds(50)) return false;
    JAGE_CHECK(kept);
    JAGE_CHECK(frames_until([&] { return width_of(doc, "box") == 260; }));
    // truncated to nothing, as a write in place starts: not taken
    JAGE_CHECK(p::write_text(sheet, ""));
    frames_for(600);
    JAGE_CHECK(width_of(doc, "box") == 260 && reloads_of(doc) == 1);
    return true;
}

JAGE_TEST(ui_hot_reload, a_file_still_being_written_is_taken_once_it_settles) {
    int passes = 1;
    while (!settling_pass() && passes < 20) ++passes;
    std::printf("    %d pass(es)\n", passes);
    JAGE_CHECK(passes < 20);
}

JAGE_TEST(ui_hot_reload, the_look_costs_little_and_shares_one_question_per_file) {
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    const Looking looking;
    jage::ecs::World w;
    (void)hud_entity(w, hud());
    Rig::present(&w);
    const auto per_look = [&](const char* what) {
        frames_for(2200);  // past the two seconds in which a fresh file is read at every look
        const sc::bindings::UiLookStats before = sc::bindings::ui_look_stats();
        frames_for(1300);
        const sc::bindings::UiLookStats after = sc::bindings::ui_look_stats();
        const std::uint64_t looks = after.looks - before.looks;
        std::printf("    %s: %llu looks, %.1f files and %.1f stat calls each, %.1f us each\n", what, static_cast<unsigned long long>(looks),
                    looks != 0 ? static_cast<double>(after.files - before.files) / static_cast<double>(looks) : 0.0,
                    looks != 0 ? static_cast<double>(after.stats - before.stats) / static_cast<double>(looks) : 0.0,
                    looks != 0 ? static_cast<double>(after.ns - before.ns) / static_cast<double>(looks) / 1e3 : 0.0);
        return std::pair<std::uint64_t, sc::bindings::UiLookStats>{looks, sc::bindings::UiLookStats{after.looks - before.looks, after.files - before.files, after.stats - before.stats, after.ns - before.ns}};
    };
    const auto [one_looks, one] = per_look("one HUD (the template's)");
    for (int i = 0; i < 39; ++i) (void)hud_entity(w, hud());
    jage::text::LocalizationSource src;
    src.base_language = "en";
    (void)src.add_language("en", "English");
    for (int i = 0; i < 59; ++i) (void)src.add_language("x" + std::to_string(i), "Language " + std::to_string(i));
    (void)src.define("hud/title");
    std::string error;
    JAGE_CHECK(src.save(p::join(rig.dir.path(), "localization"), error));
    const auto [many_looks, many] = per_look("40 HUDs of one markup, 60 languages of terms");
    JAGE_CHECK(one_looks >= 3 && many_looks >= 3);
    JAGE_CHECK(many.files > many.stats);  // the 40 documents' files are asked once per look
}

JAGE_TEST(ui_hot_reload, a_saved_markup_raises_reloaded_in_play_and_a_unit_release_does_not) {
    if (!jage::test::require_csharp()) return;
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const Looking looking;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    sc::ScriptHost host(w, sim);
    const bool loaded = host.load_assembly(sc::find_script_file("ServicesFixture.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto frame = [&] { script_frame(host, sim); };
    frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    const auto reloaded = [&] { const j::Value data = document_data(doc); const j::Value* r = data.find("reloaded"); return r != nullptr ? r->as_string() : std::string(); };
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", R"(<UI><VisualElement name="box" class="box"/><Label name="title" text="Reloaded HUD"/></UI>)"));
    JAGE_CHECK(frames_until([&] { return !reloaded().empty(); }, frame));
    std::printf("    Reloaded wrote '%s'\n", reloaded().c_str());
    JAGE_CHECK(reloaded() == "1 Reloaded HUD" && sc::bindings::ui_document_of(w, e) == doc);
    // the code reloaded: its unit's release loads the markup again, which is no saved file and raises nothing
    JAGE_CHECK(host.reload(host.units()[0].id, error));
    for (int i = 0; i < 4; ++i) frame();
    JAGE_CHECK(reloaded().empty() && sc::bindings::ui_document_of(w, e) == doc);
    JAGE_CHECK(host.unload(host.units()[0].id, error));
}

JAGE_TEST(ui_hot_reload, a_code_reload_keeps_the_sheet_order_and_resets_to_the_last_markup_that_parsed) {
    if (!jage::test::require_csharp()) return;
    Rig rig;
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const std::string markup = R"(<Label name="title" text="Narrow HUD" style="position: absolute; left: 400px; top: 300px"/>)"
                               R"(<Button name="press" text="Press" style="position: absolute; left: 600px; top: 400px; width: 100px; height: 40px"/></UI>)";
    // the markup's sheet and the component's set one property at equal specificity: the component's wins
    JAGE_CHECK(put(rig, "assets/ui/narrow.uss", ".box { width: 30px; }\n"));
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", R"(<UI><Style src="narrow.uss"/><VisualElement name="box" class="box"/>)" + markup));
    const Looking looking;
    Warnings warnings;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 60);
    const jage::ecs::Entity e = hud_entity(w, hud());
    Rig::present(&w);
    sc::ScriptHost host(w, sim);
    const bool loaded = host.load_assembly(sc::find_script_file("ServicesFixture.dll"), error);
    JAGE_CHECK(loaded);
    if (!loaded) return;
    const auto frame = [&] { script_frame(host, sim); };
    frame();
    const std::uint64_t doc = sc::bindings::ui_document_of(w, e);
    JAGE_CHECK(width_of(doc, "box") == 200);
    JAGE_CHECK(host.reload(host.units()[0].id, error));
    frame();
    std::printf("    after the code reload: box %g wide\n", static_cast<double>(width_of(doc, "box")));
    JAGE_CHECK(width_of(doc, "box") == 200 && last_sheet(doc) == "ui/hud.uss");
    // a markup saved broken, then a code reload: the reset loads the last markup that parsed, so the old code's handlers go
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", "<UI>\n<Label name=\"title\" text=\"Broken\">\n</UI>"));
    JAGE_CHECK(frames_until([&] { return warnings.count("ui/hud.xml:") >= 1; }, frame));
    const j::Value first = document_data(doc);
    const std::string first_load = first.find("load") != nullptr ? first.find("load")->as_string() : std::string();
    JAGE_CHECK(host.reload(host.units()[0].id, error));
    frame();
    const j::Value second = document_data(doc);
    const std::string second_load = second.find("load") != nullptr ? second.find("load")->as_string() : std::string();
    JAGE_CHECK(!second_load.empty() && second_load != first_load);
    for (const std::uint32_t kind : {JAGE_UI_POINTER_DOWN, JAGE_UI_POINTER_UP}) {
        JageUiEvent ev{};
        ev.kind = kind;
        ev.panel_x = 650;
        ev.panel_y = 420;
        ev.clicks = 1;
        sc::api().ui_document_pointer(doc, &ev);
    }
    frame();
    const j::Value clicked = document_data(doc);
    const j::Value* list = clicked.find("clicked");
    std::printf("    clicked by %s\n", list != nullptr ? j::write_line(*list).c_str() : "nothing");
    JAGE_CHECK(list != nullptr && list->type() == j::Type::Array && list->as_array().size() == 1 && list->as_array()[0].as_string() == second_load);
    // the markup fixed: the new code's Reloaded runs once
    JAGE_CHECK(put(rig, "assets/ui/hud.xml", R"(<UI><Style src="narrow.uss"/><VisualElement name="box" class="box"/>)" + std::string(R"(<Label name="title" text="Fixed HUD"/></UI>)")));
    const auto reloaded = [&] { const j::Value data = document_data(doc); const j::Value* r = data.find("reloaded"); return r != nullptr ? r->as_string() : std::string(); };
    JAGE_CHECK(frames_until([&] { return !reloaded().empty(); }, frame));
    std::printf("    Reloaded wrote '%s'\n", reloaded().c_str());
    JAGE_CHECK(reloaded() == "1 Fixed HUD" && width_of(doc, "box") == 200);
    JAGE_CHECK(host.unload(host.units()[0].id, error));
}

namespace {

// a 128 x 64 screen drawn on the GPU with the scene's documents over it, read back each frame (the player's screen panels)
struct Screen {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<jage::renderer::Renderer> renderer;
    jage::rhi::TextureHandle target{};
    jage::rhi::BufferHandle readback{};
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    std::vector<std::uint8_t> pixels;
    static constexpr std::uint32_t kWidth = 128, kHeight = 64;
    Screen() {
        namespace r = jage::rhi;
        dev = jage::test::try_create_native_device("services-ui-hot-reload", false);
        if (dev == nullptr) return;
        renderer = std::make_unique<jage::renderer::Renderer>(*dev);
        std::string error;
        if (!renderer->init(error)) { renderer.reset(); dev.reset(); return; }
        sc::bindings::bind_renderer(renderer.get(), dev.get());
        r::TextureDesc td;
        td.width = kWidth;
        td.height = kHeight;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
        td.name = "ui-hot-reload-target";
        target = dev->create_texture(td);
        r::BufferDesc rb;
        rb.size = kWidth * 4 * kHeight;
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "ui-hot-reload-readback";
        readback = dev->create_buffer(rb);
    }
    ~Screen() {
        if (dev == nullptr) return;
        dev->wait_idle();
        dev->destroy(target);
        dev->destroy(readback);
        sc::bindings::bind_renderer(nullptr, nullptr);
        renderer.reset();
        dev.reset();
    }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    void frame() {
        namespace r = jage::rhi;
        sc::bindings::frame(1.0f / 60.0f);
        sc::bindings::prepare_screen_panels(r::Format::RGBA8Unorm);
        dev->begin_frame();
        r::CommandList* cl = dev->create_command_list(r::QueueType::Graphics, "ui-hot-reload-frame");
        cl->begin();
        sc::bindings::record_screen_uploads(*cl);
        const r::TextureBarrier to_rt[] = {{target, state, r::ResourceState::RenderTarget}};
        cl->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "ui-hot-reload-panel";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        cl->begin_render_pass(rp);
        sc::bindings::draw_screen_panels(*cl, kWidth, kHeight);
        cl->end_render_pass();
        const r::TextureBarrier to_copy[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::CopySource}};
        cl->barrier(to_copy, {});
        cl->copy_texture_to_buffer(target, r::TextureRegion{}, readback, 0, kWidth * 4);
        cl->end();
        r::CommandList* const lists[] = {cl};
        dev->wait(r::QueueType::Graphics, dev->submit(r::QueueType::Graphics, lists));
        dev->end_frame();
        dev->destroy_command_list(cl);
        state = r::ResourceState::CopySource;
        pixels.assign(kWidth * kHeight * 4, 0);
        if (const auto* m = static_cast<const std::uint8_t*>(dev->map(readback)); m != nullptr) std::memcpy(pixels.data(), m, pixels.size());
        dev->unmap(readback);
    }
    [[nodiscard]] std::uint8_t blue_at(std::uint32_t x, std::uint32_t y) const { return pixels.size() == std::size_t{kWidth} * kHeight * 4 ? pixels[(std::size_t{y} * kWidth + x) * 4 + 2] : 0; }
};

}  // namespace

JAGE_TEST(ui_hot_reload, a_target_panel_draws_only_while_its_entity_and_document_are_shown) {
    Rig rig(128, 64);
    if (!rig.ready) { JAGE_CHECK(false); return; }
    Screen screen;
    if (!jage::test::require_graphics_device(screen.dev, "scene UI target")) return;
    const auto target = sc::api().render_texture_create("visibility", 10, 64, 32);
    char id[24];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(target));
    JAGE_CHECK(target != 0 && p::write_text(p::join(rig.dir.path(), "assets/ui/target.panel.json"),
        std::string(R"({"format":"jage-panel-settings","version":1,"target_texture":")") + id + "\"}"));
    jage::ecs::World w;
    UiDocument panel;
    panel.markup.id = kBg;
    panel.panel_settings.id = kTargetPanel;
    panel.visible = false;
    const auto e = hud_entity(w, panel);
    Rig::present(&w);
    const auto paints = [&] { screen.frame(); return sc::bindings::ui_targets_submitted() != 0; };
    JAGE_CHECK(!paints());
    w.get<UiDocument>(e)->visible = true;
    JAGE_CHECK(paints() && !paints());
    w.get<UiDocument>(e)->visible = false;
    JAGE_CHECK(!paints());
    w.set_enabled(e, false);
    JAGE_CHECK(!paints());
    w.get<UiDocument>(e)->visible = true;
    JAGE_CHECK(!paints());
    w.set_enabled(e, true);
    JAGE_CHECK(paints() && !paints());
    Rig::present(nullptr);
    screen.dev->wait_idle();
    sc::api().texture_destroy(target);
}

JAGE_TEST(ui_hot_reload, a_saved_stylesheet_reaches_the_screens_pixels_within_300_ms) {
    Rig rig(Screen::kWidth, Screen::kHeight);
    JAGE_CHECK(rig.ready);
    if (!rig.ready) return;
    Screen screen;
    if (!jage::test::require_graphics_device(screen.dev != nullptr, "the save-to-pixels time")) return;
    const Looking looking;
    jage::ecs::World w;
    (void)hud_entity(w, hud());
    Rig::present(&w);
    const auto frame = [&] { screen.frame(); };
    frame();
    const std::string sheet = p::join(rig.dir.path(), "assets/ui/hud.uss");
    const auto colour = [](bool blue) { return std::string(".box { position: absolute; left: 0px; top: 0px; width: 200px; height: 100px; background-color: ") + (blue ? "#0000ff" : "#ff0000") + "; }\n"; };
    JAGE_CHECK(frames_until([&] { return screen.blue_at(4, 4) < 16; }, frame));
    // each save alternates the box's colour; the time runs from the write to the first frame read back with the new colour
    const auto median_ms = [&] {
        std::vector<double> times;
        bool blue = false;
        for (int save = 0; save < 20; ++save) {
            blue = !blue;
            pause_ms((save * 53) % 250);  // the saves spread over the look's 0.25 s period
            const jage::core::Nanoseconds start = jage::core::now();
            if (!p::write_text(sheet, colour(blue))) return 1e9;
            if (!frames_until([&] { return (screen.blue_at(4, 4) > 200) == blue; }, frame)) return 1e9;
            times.push_back(static_cast<double>(jage::core::now() - start) / 1e6);
        }
        std::ranges::sort(times);
        std::printf("    save to pixels: fastest %.1f ms, median %.1f ms, slowest %.1f ms\n", times.front(), (times[9] + times[10]) / 2, times.back());
        return (times[9] + times[10]) / 2;
    };
    JAGE_CHECK(jage::test::timing_bound("hot reload, file write to changed frame, median of 20 saves", jage::test::Bound::AtMost, 300, "ms", median_ms));
}
