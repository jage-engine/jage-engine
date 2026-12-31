// A module's editor library: a panel with its place in the Window menu, a command and its channel class, and a probe of the engine's files.
#include <memory>
#include <string>

#include "jage/core/probes.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/schema.hpp"
#include "jage/shaders/compiler.hpp"

struct FixtureMarker {
    double size = 1;
};
JAGE_COMPONENT(FixtureMarker, 1) { JAGE_FIELD(size).doc("metres"); }

namespace ed = jage::editor;

namespace {

class FixturePanel : public ed::Panel {
public:
    [[nodiscard]] std::string_view id() const noexcept override { return "fixture"; }
    void build(ed::Session&, jage::ui::Element& root) override { ed::add_child(root, "Label", "fixture-label", "", "fixture"); }
};
std::unique_ptr<ed::Panel> make_panel() { return std::make_unique<FixturePanel>(); }

constexpr ed::CommandParam kNone[] = {{"", "", ""}};
ed::CommandResult greet(ed::Session&, const ed::CommandArgs&) { return ed::CommandResult::success(jage::core::json::Value("fixture")); }

bool panel_and_command_are_registered() { return ed::panel_info("fixture") != nullptr && ed::make_panel("fixture") != nullptr && ed::find_editor_command("fixture.greet") != nullptr; }

bool engine_files_are_found() {
    const std::string files[] = {ed::editor_theme_path(), jage::shaders::editor_shader_directory() + "/viewport.slang", jage::shaders::engine_library_path() + "/renderer"};
    for (const std::string& file : files)
        if (!jage::platform::exists(file)) return false;
    return true;
}

}  // namespace

JAGE_EDITOR_PANEL("fixture", "Fixture", &make_panel, "build", 0);
JAGE_EDITOR_COMMAND("fixture.greet", "Greet", "Play", "", "answers with the module's name", kNone, &greet, false, false, false, None);
JAGE_EDITOR_CHANNEL_CLASS("fixture.greet", ed::ChannelClass::Open, "", "");
JAGE_TEST_SCENE_PROBE("fixture-editor", "fixture", &panel_and_command_are_registered);
JAGE_TEST_SCENE_PROBE("fixture-engine-files", "fixture", &engine_files_are_found);
