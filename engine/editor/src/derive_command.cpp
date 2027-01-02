#include <algorithm>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {
namespace {

// The CLI's own command as an operation: the same list, counts and failures.
CommandResult asset_derive(Session& s, const CommandArgs& a) {
    const std::string world = a.str("world"), platform = a.str("platform");
    const bool shaders = a.flag("shaders");
    std::string error;
    // names, never options or paths: the platform's names the folder of an export package
    if (const scene::DocumentEntry* e = s.project()->document(world); !world.empty() && (e == nullptr || e->kind != "world")) return CommandResult::fail("the project has no world " + world);
    if (platform.size() > 64 || platform.starts_with("-") || !std::ranges::all_of(platform, [](char c) { return c == '_' || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }))
        return CommandResult::fail("platform: an exporter's name (letters, digits, - and _), not a path");
    if (shaders && !(world.empty() && platform.empty())) return CommandResult::fail("shaders: the whole project's materials for this machine, without world and platform");
    if (!s.settle_work(error)) return CommandResult::fail("cannot derive while terrain writes are pending: " + error);
    // the child reads the files
    return saved_first(s, "asset.derive", a, {.all = true}, true, [world, platform, shaders, wait = a.flag("wait")](Session& to) {
        std::string why, program;
        if (!to.settle_work(why)) return CommandResult::fail("cannot derive yet: " + why);  // what the save began
        if (!to.tool_program(program, why)) return CommandResult::fail(why);
        std::vector<std::string> args{"assets", "derive", to.project_folder()};
        if (!world.empty()) args.insert(args.end(), {"--world", world});
        if (!platform.empty()) args.insert(args.end(), {"--platform", platform});
        if (shaders) args.emplace_back("--shaders");
        const std::string title = "Derive " + (world.empty() ? std::string(jage::platform::file_name(to.project_folder())) : world);
        // a cancel lets the child finish the item it is at
        return start_operation(to, jage::platform::OperationDesc{title, jage::platform::ProgramClass::Engine, std::move(program), std::move(args), "derive"}, wait, {}, jage::platform::OperationStop{.close_records = true, .kill_after_ms = 60'000});
    });
}

constexpr CommandParam kDerive[] = {{"world", "string", "one world of the project; the whole project by default"},
                                    {"platform", "string", "a platform of jage build (its exporters' names); this machine's by default"},
                                    {"shaders", "bool", "the shader programs alone, for the whole project on this machine"},
                                    {"wait", "bool", "answer with the counts when it ended instead of the operation's id at once"}};

}  // namespace
}  // namespace jage::editor

JAGE_EDITOR_COMMAND("asset.derive", "Derive Everything", "Asset", "", "derives everything the project or one world needs on a platform into the project's cache, so that opening it derives nothing; counts per kind and failures by asset (jage assets derive)", jage::editor::kDerive, &jage::editor::asset_derive, true, false, false, None);
