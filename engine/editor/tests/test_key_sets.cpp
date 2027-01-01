#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/key_sets.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;

// What a library brings: a panel with a mode, its keys in the editor's own set, a mouse action each for a press, and a set to switch to.
namespace {

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

struct Ran { int mark = 0, cut = 0, scene = 0, z = 0, a = 0; std::string pressed; bool editing = false; };
Ran& ran() { static Ran r; return r; }

class KeyTestPanel final : public ed::Panel {
public:
    std::string_view id() const noexcept override { return "keytest"; }
    std::string_view key_mode(const ed::Session&) const override { return ran().editing ? "edit" : ""; }
    void build(ed::Session& s, jage::ui::Element& root) override {
        jage::ui::Element& canvas = ed::add_child(root, "Canvas", "keytest-canvas", "jage-grow");
        canvas.on_pointer = [this, &s](jage::ui::Element&, const jage::ui::PointerEventRef& ev) {
            if (ev.kind == "down") ran().pressed = ed::pointer_action(s, id(), key_mode(s), ev);
        };
    }
};

template <int Ran::*Count> ed::CommandResult count(ed::Session&, const ed::CommandArgs&) { ++(ran().*Count); return ed::CommandResult::success(); }

constexpr ed::KeyBinding kPanelKeys[] = {
    {"keytest", "keytest.mark", "N"}, {"keytest/edit", "keytest.cut", "N"}, {"viewport", "keytest.scene", "N"}, {"keytest", "keytest.z", "Z"}, {"keytest", "keytest.a", "A"},
    {"keytest", "keytest.paint", "Left Mouse"}, {"keytest", "keytest.line", "Shift+Left Mouse"}, {"keytest", "keytest.steps", "Ctrl+Shift+Left Mouse"},
    {"keytest", "keytest.size", "Ctrl+Right Mouse"}, {"keytest", "keytest.stencil", "S+Left Mouse"},
};
constexpr ed::KeyBinding kOtherKeys[] = {
    {"", "tool.move", "G"}, {"", "tool.rotate", "R"}, {"", "tool.scale", "S"}, {"keytest", "keytest.z", "J"}, {"keytest", "keytest.a", ""}, {"keytest", "camera.orbit", "Middle Mouse"},
};

}  // namespace

namespace jage::editor {
JAGE_EDITOR_PANEL(.id = "keytest", .title = "Key Test", .make = [] { return std::unique_ptr<Panel>(std::make_unique<KeyTestPanel>()); }, .menu_beside = "build", .chapter = 14);
JAGE_EDITOR_KEY_MODE("keytest/edit", "Key Test, Edit");
JAGE_EDITOR_KEYS("keytest", kPanelKeys);
JAGE_EDITOR_KEY_SET("keytest-other", "Other", "keys of another program", kOtherKeys);
JAGE_EDITOR_MOUSE_ACTION("keytest.paint", "Paint", "Key Test", "", "a stroke");
JAGE_EDITOR_MOUSE_ACTION("keytest.line", "Line", "Key Test", "", "a straight stroke");
JAGE_EDITOR_MOUSE_ACTION("keytest.steps", "Line in Steps", "Key Test", "", "a straight stroke in steps");
JAGE_EDITOR_MOUSE_ACTION("keytest.size", "Size", "Key Test", "", "the brush's size");
JAGE_EDITOR_MOUSE_ACTION("keytest.stencil", "Stencil", "Key Test", "", "moves the stencil");
JAGE_EDITOR_COMMAND("keytest.mark", "Key Test Mark", "Tools", "", "counts a run", {}, &count<&Ran::mark>, false, false, false, None);
JAGE_EDITOR_COMMAND("keytest.cut", "Key Test Cut", "Tools", "", "counts a run", {}, &count<&Ran::cut>, false, false, false, None);
JAGE_EDITOR_COMMAND("keytest.scene", "Key Test Scene", "Tools", "", "counts a run", {}, &count<&Ran::scene>, false, false, false, None);
JAGE_EDITOR_COMMAND("keytest.z", "Key Test Z", "Tools", "", "counts a run", {}, &count<&Ran::z>, false, false, false, None);
JAGE_EDITOR_COMMAND("keytest.a", "Key Test A", "Tools", "", "counts a run", {}, &count<&Ran::a>, false, false, false, None);
}  // namespace jage::editor

namespace {

struct ScopedEnv {
    std::string name, prior;
    bool had = false;
    ScopedEnv(std::string key, const std::string& value) : name(std::move(key)) { had = p::get_env(name, prior); JAGE_CHECK(p::set_env(name, value)); }
    ~ScopedEnv() { if (had) (void)p::set_env(name, prior); else (void)p::unset_env(name); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
};

// An editor with the test panel beside the Scene view, and a user with files of their own.
struct Editor {
    jage::test::TempDir temp;
    std::string file;
    ScopedEnv prefs, state;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    bool ok = false;
    explicit Editor(const char* tag)
        : temp(tag), file(p::join(temp.path(), "editor-preferences.json")), prefs("JAGE_EDITOR_PREFS", file), state("JAGE_EDITOR_STATE", p::join(temp.path(), "editor-state.json")) {
        ran() = {};
        s.autosave_enabled = false;
        app = std::make_unique<ed::EditorApp>(s, true);
        const std::string folder = p::join(temp.path(), "proj");
        std::string error;
        if (!jage::scene::Project::create(folder, "KeySets", error) || !app->init(error) || !app->open_project(folder, error)) { std::printf("    %s\n", error.c_str()); return; }
        app->set_size(1440, 900);
        ok = s.run("window.dock", obj({{"panel", j::Value("keytest")}, {"beside", j::Value("inspector")}, {"edge", j::Value("top")}})).ok && app->frame(0.016f) && app->frame(0.016f);
    }
    ~Editor() { app.reset(); }
    Editor(const Editor&) = delete;
    Editor& operator=(const Editor&) = delete;

    jage::ui::Document& doc() { return *app->main_window().doc; }
    void send(p::Event e) { e.window = app->main_window().window; app->handle_event(e); JAGE_CHECK(app->frame(0.016f)); }
    void mouse(std::string_view element, p::MouseButton button, const p::Modifiers& mods = {}, float drag = 0) {
        const jage::ui::Element* at = doc().root().find(element);
        for (int i = 0; i < 8 && at == nullptr; ++i) { JAGE_CHECK(app->frame(0.016f)); at = doc().root().find(element); }  // a list fills its rows once it has a size
        if (at == nullptr) std::printf("    no %.*s\n", static_cast<int>(element.size()), element.data());
        JAGE_CHECK(at != nullptr);
        if (at == nullptr) return;
        const jage::ui::Rect r = at->box().world;
        p::Event e;
        e.button = button;
        e.mods = mods;
        e.x = r.x + r.width * 0.5f;
        e.y = r.y + r.height * 0.5f;
        e.type = p::EventType::MouseDown;
        send(e);
        if (drag != 0) { e.x += drag; e.type = p::EventType::MouseMove; send(e); }
        e.type = p::EventType::MouseUp;
        send(e);
    }
    void key(p::Key place, bool down, const p::Modifiers& mods = {}, p::Key printed = p::Key{}) {
        p::Event e;
        e.type = down ? p::EventType::KeyDown : p::EventType::KeyUp;
        e.key = place;
        e.printed = printed;
        e.mods = mods;
        send(e);
    }
    void tap(p::Key place, const p::Modifiers& mods = {}, p::Key printed = p::Key{}) { key(place, true, mods, printed); key(place, false, mods, printed); }
    [[nodiscard]] std::vector<std::string> table() const {
        std::vector<std::string> out;
        const std::span<const ed::KeyRow> rows = ed::key_table(s).rows();
        for (const ed::KeyRow& r : rows) out.push_back(ed::key_id(r.place, r.action) + " = " + r.keys);
        return out;
    }
    bool bind(const char* action, const char* keys, const char* place = "") {
        return s.run("shortcuts.bind", obj({{"command", j::Value(action)}, {"shortcut", j::Value(keys)}, {"place", j::Value(place)}})).ok;
    }
    bool use(const char* set) { return s.run("shortcuts.use", obj({{"set", j::Value(set)}})).ok; }
    std::string keys(const char* action, const char* place = "") const { const ed::KeyRow* r = ed::key_table(s).find(place, action); return r != nullptr ? r->keys : std::string(); }
};
constexpr p::Modifiers kCommand{false, false, false, true}, kShift{true, false, false, false}, kAlt{false, false, true, false}, kCommandShift{true, false, false, true};  // shift, control, alt, super

}  // namespace

// The panel pressed last has the letter, its mode before it, and a shortcut of everywhere in between leaves the panel its keys.
JAGE_TEST(key_sets, a_letter_does_one_thing_in_a_panel_and_another_in_the_scene_view) {
    Editor e("keys-place");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    e.mouse("keytest-canvas", p::MouseButton::Left);
    e.tap(p::Key::N);
    JAGE_CHECK(ran().mark == 1 && ran().scene == 0 && ran().cut == 0);
    e.tap(p::Key::A, kCommand);
    e.tap(p::Key::N);
    JAGE_CHECK(ran().mark == 2 && ran().scene == 0);
    ran().editing = true;
    e.tap(p::Key::N);
    JAGE_CHECK(ran().cut == 1 && ran().mark == 2);
    e.mouse("viewport-canvas", p::MouseButton::Middle);
    e.tap(p::Key::N);
    JAGE_CHECK(ran().scene == 1 && ran().cut == 1 && ran().mark == 2);
}

JAGE_TEST(key_sets, switching_the_set_and_back_restores_every_key_own_changes_included) {
    Editor e("keys-other-set");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.bind("scene.save", "Cmd+Alt+S") && e.bind("keytest.mark", "J", "keytest") && e.bind("tool.hand", ""));
    const std::vector<std::string> before = e.table();
    JAGE_CHECK(e.use("keytest-other"));
    // the set's keys, the own ones over them: J stays with the own change, and what the set gave it to has none
    JAGE_CHECK(e.keys("tool.move") == "G" && e.keys("tool.rotate") == "R" && e.keys("tool.scale") == "S" && e.keys("keytest.a", "keytest").empty());
    JAGE_CHECK(e.keys("scene.save") == "Ctrl+Alt+S" && e.keys("keytest.mark", "keytest") == "J" && e.keys("tool.hand").empty() && e.keys("keytest.z", "keytest").empty());
    const ed::KeyRow* lost = ed::key_table(e.s).find("keytest", "keytest.z");
    JAGE_CHECK(lost != nullptr && lost->taken_by == "keytest.mark");
    std::string text;
    JAGE_CHECK(p::read_text(e.file, text) && text.find("keytest-other") != std::string::npos && text.find("keytest:keytest.mark") != std::string::npos);
    JAGE_CHECK(e.use("editor") && e.table() == before);
    JAGE_CHECK(e.s.run("edit.undo").ok && ed::key_set_in_use(e.s) == "keytest-other" && e.s.run("edit.redo").ok && e.table() == before);
    JAGE_CHECK(!e.use("none"));
}

// The key that prints Z on each layout runs the panel's Z, whatever its place, and the same for A.
JAGE_TEST(key_sets, the_printed_letter_counts_in_a_panel_on_german_french_and_us_keyboards) {
    Editor e("keys-layouts");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    struct Layout { const char* id; p::Key z, a; std::uint16_t z_code, a_code; };
    constexpr Layout kLayouts[] = {{"com.apple.keylayout.German", p::Key::Y, p::Key::A, 0x10, 0x00}, {"com.apple.keylayout.French", p::Key::W, p::Key::Q, 0x0D, 0x0C}, {"com.apple.keylayout.US", p::Key::Z, p::Key::A, 0x06, 0x00}};
    e.mouse("keytest-canvas", p::MouseButton::Left);
    int runs = 0;
    for (const Layout& l : kLayouts) {
        e.tap(l.z, {}, p::Key::Z);
        e.tap(l.a, {}, p::Key::A);
        ++runs;
        JAGE_CHECK(ran().z == runs && ran().a == runs);
#if defined(__APPLE__)
        // the system's own layout: the key goes through the window view's key methods
        JAGE_CHECK(p::backend::macos_use_keyboard_layout(l.id));
        for (const std::uint16_t code : {l.z_code, l.a_code}) {
            for (const bool down : {true, false}) p::backend::macos_deliver_key(e.app->main_window().window, code, {}, down);
            std::vector<p::Event> events;
            (void)p::poll_events(events);
            for (const p::Event& ev : events) e.send(ev);
        }
        ++runs;
        JAGE_CHECK(ran().z == runs && ran().a == runs);
#endif
    }
#if defined(__APPLE__)
    (void)p::backend::macos_use_keyboard_layout("");
#endif
}

JAGE_TEST(key_sets, a_press_finds_its_action_by_button_ctrl_shift_alt_and_a_held_key) {
    Editor e("keys-mouse");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto pressed = [&e](p::MouseButton button, const p::Modifiers& mods = {}) { ran().pressed = "none"; e.mouse("keytest-canvas", button, mods); return ran().pressed; };
    JAGE_CHECK(pressed(p::MouseButton::Left) == "keytest.paint" && pressed(p::MouseButton::Left, kShift) == "keytest.line" && pressed(p::MouseButton::Left, kCommandShift) == "keytest.steps");
    JAGE_CHECK(pressed(p::MouseButton::Right, kCommand) == "keytest.size" && pressed(p::MouseButton::Right) == "camera.look" && pressed(p::MouseButton::Left, kAlt) == "camera.orbit");
    const std::string tool = e.s.tool;
    e.key(p::Key::S, true);
    JAGE_CHECK(pressed(p::MouseButton::Left) == "keytest.stencil");
    e.key(p::Key::S, false);
    JAGE_CHECK(pressed(p::MouseButton::Left) == "keytest.paint" && e.s.tool == tool);
    // a command takes no button, a mouse action no key, and S alone is held for the mouse there
    JAGE_CHECK(!e.bind("scene.save", "Ctrl+Left Mouse") && !e.bind("camera.orbit", "O") && !e.bind("keytest.mark", "S", "keytest") && e.bind("keytest.mark", "S", "viewport"));
}

JAGE_TEST(key_sets, the_camera_of_the_scene_view_goes_by_the_buttons_a_person_gives_it) {
    Editor e("keys-camera");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto turned = [&e](p::MouseButton button, const p::Modifiers& mods) {
        const float yaw = e.s.camera.yaw;
        e.mouse("viewport-canvas", button, mods, 60);
        return std::fabs(e.s.camera.yaw - yaw) > 1e-4f;
    };
    JAGE_CHECK(turned(p::MouseButton::Left, kAlt) && !turned(p::MouseButton::Middle, {}));
    JAGE_CHECK(e.bind("camera.pan", "Shift+Middle Mouse") && e.bind("camera.orbit", "Middle Mouse"));
    JAGE_CHECK(turned(p::MouseButton::Middle, {}) && !turned(p::MouseButton::Middle, kShift) && !turned(p::MouseButton::Left, kAlt));
}

JAGE_TEST(key_sets, the_keys_page_switches_the_set_and_takes_a_mouse_button) {
    Editor e("keys-page");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("prefs.open", obj({{"page", j::Value("keys")}})).ok && e.app->frame(0.016f) && e.app->frame(0.016f));
    jage::ui::Element* set = e.doc().root().find("prefs-keys-set");
    JAGE_CHECK(set != nullptr && set->on_change);
    if (set == nullptr || !set->on_change) return;
    set->set_selected_index(1);
    set->on_change(*set);
    JAGE_CHECK(ed::key_set_in_use(e.s) == "keytest-other" && e.app->frame(0.016f));
    ed::PreferencesUiState& ui = ed::preferences_ui_state(e.s);
    jage::ui::Element* const search = e.doc().root().find("prefs-keys-search");
    JAGE_CHECK(search != nullptr && search->on_text_changed);
    if (search == nullptr || !search->on_text_changed) return;
    search->set_text("camera.pan");
    search->on_text_changed(*search);
    JAGE_CHECK(e.app->frame(0.016f) && e.app->frame(0.016f));
    const std::string before = e.keys("camera.pan");
    e.mouse("prefs-key-camera.pan", p::MouseButton::Left);
    JAGE_CHECK(ui.rebinding_command == "camera.pan");
    // a press beside the field is no answer, and the left button alone stays the selection's
    e.mouse("prefs-page-title", p::MouseButton::Right, kCommand);
    JAGE_CHECK(e.keys("camera.pan") == before && ui.rebinding_command == "camera.pan");
    e.mouse("prefs-key-camera.pan", p::MouseButton::Left);
    JAGE_CHECK(e.keys("camera.pan") == before && !ui.conflict_message.empty() && !e.bind("camera.orbit", "Left Mouse", "viewport") && e.bind("keytest.paint", "Left Mouse", "viewport"));
    ui.rebinding_command = "camera.pan";
    e.mouse("prefs-key-camera.pan", p::MouseButton::Right, kCommand);
    JAGE_CHECK(e.keys("camera.pan") == "Ctrl+Right Mouse" && ui.rebinding_command.empty());
}

// Keys are refused within their place alone, and no library's keys meet another's.
JAGE_TEST(key_sets, a_conflict_is_one_of_the_same_place) {
    Editor e("keys-conflict");
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const ed::CommandResult there = e.s.run("shortcuts.bind", obj({{"command", j::Value("keytest.cut")}, {"shortcut", j::Value("N")}, {"place", j::Value("keytest")}}));
    JAGE_CHECK(!there.ok && there.error.find("keytest.mark") != std::string::npos);
    JAGE_CHECK(e.bind("keytest.cut", "N", "console") && e.bind("keytest.cut", "W", "keytest") && !e.bind("keytest.cut", "W") && !e.bind("keytest.cut", "P", "nowhere"));
    const std::vector<std::string> problems = ed::key_set_problems();
    for (const std::string& why : problems) std::printf("    %s\n", why.c_str());
    JAGE_CHECK(problems.empty());
}
