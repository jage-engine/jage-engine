// project.settings and project.set: the base rate and the window's size in project.json (manual 14, "What the game runs with").
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "edit_step.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/renderer_features.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/sim/sim.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

struct Setting { std::string_view name, section; double most; };
constexpr Setting kSettings[] = {{"base_rate_hz", "time", sim::kMaxBaseHz}, {"default_width", "player", 16384}, {"default_height", "player", 16384}, {"triangle_budget", "renderer", 2147483647}};

CommandResult project_settings(Session& s, const CommandArgs&) {
    std::uint32_t width = 0, height = 0;
    project_size(s, width, height);
    return CommandResult::success(Value(Object{{"view", Value(project_view_is_2d(s) ? "2d" : "3d")},
                                               {"triangle_budget", Value(static_cast<std::int64_t>(project_triangle_budget(s)))},
                                               {"base_rate_hz", Value(static_cast<std::int64_t>(scene::project_base_rate(*s.project(), sim::kDefaultBaseHz)))},
                                               {"default_width", Value(static_cast<std::int64_t>(width))}, {"default_height", Value(static_cast<std::int64_t>(height))}}));
}
CommandResult project_set(Session& s, const CommandArgs& a) {
    const std::string field = a.str("field");
    if (field == "view") {
        const std::string view = a.str("value");
        if (view != "2d" && view != "3d") return CommandResult::fail("view takes 2d or 3d");
        EditStep step(s, "Set view", "project view");
        Value& settings = step.project();
        if (settings.type() != Type::Object) settings = Value(Object{});
        settings.set("view", Value(view));
        std::string error;
        if (!step.done(error)) return CommandResult::fail(error);
        s.touch("project");
        s.touch("tool");
        CommandResult r = project_settings(s, a);
        r.value.set("save", s.project_save_result());
        return r;
    }
    const Setting* is = nullptr;
    for (const Setting& x : kSettings) if (x.name == field) is = &x;
    if (is == nullptr) return CommandResult::fail("no setting " + field + ": the fields are view, base_rate_hz, default_width and default_height, and triangle_budget; app.set sets the game's name, version and icon");
    const double given = a.num("value", std::nan(""));
    const int least = is->section == "renderer" ? 0 : 1;
    if (!(given >= least && given <= is->most) || given != std::floor(given)) return CommandResult::fail(field + " takes a whole number from " + std::to_string(least) + " to " + std::to_string(static_cast<std::int64_t>(is->most)));
    EditStep step(s, "Set " + field, "project " + field);
    Value& settings = step.project();
    if (settings.type() != Type::Object) settings = Value(Object{});
    if (const Value* section = settings.find(is->section); section == nullptr) settings.set(is->section, Value(Object{}));
    else if (section->type() != Type::Object) return CommandResult::fail("settings." + std::string(is->section) + " in project.json is no object");
    settings.find(is->section)->set(field, Value(static_cast<std::int64_t>(given)));
    const bool rate = is->section == "time";
    if (rate) step.follow([](Session& in, bool) { if (!in.playing()) in.load_project_settings(); });
    std::string error;
    if (!step.done(error)) return CommandResult::fail(error);
    if (rate && !s.playing()) {  // a running game keeps its clock
        s.sim_base_hz = static_cast<std::uint32_t>(given);  // in place of what sim.configure set for this session
        s.load_project_settings();
    }
    if (is->section == "renderer") s.renderer_features_changed();
    s.touch("build");
    CommandResult r = project_settings(s, a);
    r.value.set("save", s.project_save_result());
    return r;
}

constexpr CommandParam kNothing[] = {{"", "", "", false}};
constexpr CommandParam kSet[] = {
    {"field", "string", "view (2d or 3d), triangle_budget (0 turns it off), base_rate_hz (steps a second), default_width or default_height (the game's window in points)", true},
    {"value", "any", "2d or 3d for view; otherwise a whole number: triangle budget 0 to 2147483647, rate 1 to 1000000, size 1 to 16384", true},
};
}  // namespace

void link_project_setting_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("project.settings", "Project Settings", "Project", "", "the frame triangle budget, the base rate and the window's size in points a game runs with, from project.json or as they are without an entry there", kNothing, &project_settings, true, false, false, None);
JAGE_EDITOR_COMMAND("project.set", "Set Project Setting", "Project", "", "sets the frame triangle budget, base rate or the size of the game's window in project.json and saves it; the next Play runs with it", kSet, &project_set, true, false, true, None);
