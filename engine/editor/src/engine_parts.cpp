// engine.part.* editor commands and the question before a download (manual 01, "Engine parts").
#include <algorithm>
#include <mutex>
#include <set>
#include <string>

#include "engine_parts.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Needs {
    std::mutex mutex;
    std::set<std::string> asked_for, declined;
    std::string group;  // the operation that ended for lack of one
    platform::OperationDesc build;  // the newest build, to start it again
};
Needs& needs() {
    static Needs n;
    return n;
}

constexpr std::string_view kHow = ": engine.part.install (Tools > Install Engine Parts) fetches it";

// Any thread: the frame's thread asks and starts the download, the caller's work ends with the reason.
bool ask_later(std::string_view part, std::string& error) {
    build::EnginePart lacking;
    if (!build::running_engine_lacks(part, lacking)) return build::running_engine_has(part);
    error = build::missing_part_text(lacking) + std::string(kHow);
    if (core::mcp_call()) return false;
    Needs& n = needs();
    const std::lock_guard lock(n.mutex);
    if (!n.declined.contains(lacking.name)) n.asked_for.insert(lacking.name);
    return false;
}

Value part_json(const build::EnginePart& p) {
    return Value(Object{{"name", Value(p.name)}, {"purpose", Value(std::string(build::engine_part_purpose(p.name)))}, {"installed", Value(p.installed)}, {"download", Value(p.download)}, {"bytes", Value(p.bytes)}});
}

// the engine this editor runs from, never the one another program made current
bool own_engine(build::InstalledEngine& x, std::string& error) {
    if (!build::find_engine({}, {}, x, error)) return false;
    if (!x.running) error = "this editor runs from a build tree, which has no parts: jage engine part list names those of an installed engine";
    return x.running;
}

CommandResult part_list(Session&, const CommandArgs&) {
    build::InstalledEngine x;
    std::string error;
    if (!own_engine(x, error)) return CommandResult::fail(error);
    Array rows;
    for (const build::EnginePart& p : build::engine_parts(x)) rows.push_back(part_json(p));
    return CommandResult::success(Value(Object{{"commit", Value(x.manifest.engine_commit)}, {"folder", Value(x.folder)}, {"parts", Value(std::move(rows))}}));
}

CommandResult part_install(Session& s, const CommandArgs& a) {
    build::InstalledEngine x;
    std::string error, program;
    if (!own_engine(x, error)) return CommandResult::fail(error);
    std::vector<std::string> names;
    if (const Value* v = a.get("names"); v != nullptr && v->type() == core::json::Type::Array)
        for (const Value& n : v->as_array()) names.push_back(n.as_string());
    if (!x.app.empty()) return CommandResult::fail(x.app + " holds every part of its engine; to mend one, " + build::part_repair(build::kPartDotnet));
    PartChoice choice;
    if (!choose_parts(build::engine_parts(x), std::move(names), choice, error) || !s.tool_program(program, error)) return CommandResult::fail(error);
    std::vector<std::string> args{"engine", "part", "install"};
    std::string listed;
    for (const std::string& name : choice.names) {
        args.push_back(name);
        listed += (listed.empty() ? "" : ", ") + name;
    }
    args.insert(args.end(), {"--commit", x.manifest.engine_commit});
    return start_operation(s, platform::OperationDesc{"Install " + listed + " of the engine, " + build::download_size(choice.download), platform::ProgramClass::Engine, std::move(program), std::move(args), "engine"}, a.flag("wait"), &parts_arrived);
}

CommandResult part_remove(Session& s, const CommandArgs& a) {
    build::InstalledEngine x;
    build::EnginePartResult r;
    std::string error;
    if (!own_engine(x, error) || !build::remove_engine_part({}, x.manifest.engine_commit, a.str("name"), r, error)) return CommandResult::fail(error);
    ++s.engine_parts_revision;
    return CommandResult::success(part_json(r.part));
}

// the play, build or compile that lacked something starts again
void go_on(Session& s) {
    std::string group;
    platform::OperationDesc build;
    const bool goes_on = s.project_code_open();  // a play, a build and the scripts' compile are not for a caller without project code: they wait on
    {
        Needs& n = needs();
        const std::lock_guard lock(n.mutex);
        if (goes_on) group.swap(n.group);
        build = n.build;
        n.declined.clear();
    }
    if (!goes_on || !s.has_project()) return;
    if (group == "play") {
        if (const CommandResult r = s.run("play.start"); !r.ok) s.log(core::Severity::Error, "play", r.error);
    } else if (group == "build") {
        const CommandResult r = start_operation(s, build, false, [](Session& session, const platform::OperationState&) { session.touch("build"); });
        if (!r.ok) s.log(core::Severity::Error, "build", r.error);
    } else if (s.frame_loop && s.play_compiles()) {
        (void)s.start_schema_build();
    }
}

void ask_for_parts(Session& s) {
    if (!s.ask_engine_part || s.unattended()) return;
    std::set<std::string> names;
    std::string group, platform_name;
    {
        Needs& n = needs();
        const std::lock_guard lock(n.mutex);
        if (n.asked_for.empty()) return;
        for (const platform::OperationState& o : s.operations().list())
            if (o.group == "engine" && o.stage == platform::OperationState::Stage::Running) return;
        names.swap(n.asked_for);
        group = n.group;
        const auto named = std::ranges::find(n.build.args, "--platform");
        if (named != n.build.args.end() && named + 1 != n.build.args.end()) platform_name = *(named + 1);
    }
    std::vector<build::ListedPlayer> players;
    if (group == "build") {
        // a build needs the player, the compiler and its packs: one question for all it lacks
        scripting::Toolchain tc;
        std::string ignored;
        for (const std::string_view part : {build::kPartPlayer, build::kPartAot})
            if (build::running_engine_lacks(part)) names.emplace(part);
        if (!scripting::find_toolchain(tc, ignored) && build::running_engine_lacks(build::kPartDotnet)) names.emplace(build::kPartDotnet);
        players = build::missing_players(platform_name, build::android::project_abis(s.project_folder()));
        // the simulator's build of a platform lacks another player than the release has
        if (std::ranges::none_of(players, [&](const build::ListedPlayer& p) { return names.contains(p.name); })) players.clear();
    }
    std::string text;
    std::uint64_t bytes = 0;
    Array list;
    for (const std::string& name : names) {
        build::EnginePart p;
        if (!build::running_engine_lacks(name, p)) continue;
        text += "- " + std::string(build::engine_part_purpose(name)) + " (" + build::download_size(p.download) + ")\n";
        bytes += p.download;
        list.emplace_back(name);
    }
    for (const build::ListedPlayer& p : players) {
        names.insert(p.name);
        text += "- " + build::player_purpose(p) + " (" + build::download_size(p.size) + ")\n";
        bytes += p.size;
    }
    if (list.empty() && players.empty()) return;
    text = "The engine was installed without " + std::string(list.size() + players.size() == 1 ? "a part" : "parts") + " this needs:\n" + text + "\nDownload " + build::download_size(bytes) + " now?";
    if (!s.ask_engine_part(text)) {
        Needs& n = needs();
        const std::lock_guard lock(n.mutex);
        n.declined.insert(names.begin(), names.end());
        n.group.clear();
        return;
    }
    if (!players.empty()) {
        // the build that starts again loads them itself, with its progress and its Cancel
        Needs& n = needs();
        const std::lock_guard lock(n.mutex);
        n.build.args.insert(n.build.args.begin() + 1, "--load-player");
    }
    if (list.empty()) { go_on(s); return; }
    if (const CommandResult r = s.run("engine.part.install", Value(Object{{"names", Value(std::move(list))}})); !r.ok) s.log(core::Severity::Error, "engine", r.error);
}

constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kInstall[] = {{"names", "array", "the parts to fetch (engine.part.list), a damaged one again; every one the engine lacks by default"}, {"wait", "bool", "return when it ended (default false with a window)"}};
constexpr CommandParam kRemove[] = {{"name", "string", "the part to remove", true}};

}  // namespace

// what waited for a part goes on once it is there
void parts_arrived(Session& s, const platform::OperationState& o) {
    ++s.engine_parts_revision;
    if (o.stage != platform::OperationState::Stage::Succeeded) return;
    s.log(core::Severity::Info, "engine", o.title + ": done");
    go_on(s);
}

void ask_before_engine_parts() {
    core::set_engine_part_provider({&build::running_engine_lacks, &ask_later, &build::part_repair});
    // the children this editor starts end with the part's name instead of a download nobody was asked about
    (void)platform::set_env(std::string(build::kEnginePartsVariable), "ask");
}

void note_build(const platform::OperationDesc& desc) {
    Needs& n = needs();
    const std::lock_guard lock(n.mutex);
    n.build = desc;
}

void note_missing_part(const platform::OperationState& o) {
    if (o.stage != platform::OperationState::Stage::Failed) return;
    const std::string part = build::missing_part_of(o.error);
    if (part.empty()) return;
    Needs& n = needs();
    const std::lock_guard lock(n.mutex);
    if (n.declined.contains(part) && o.group != "play" && o.group != "build") return;
    n.asked_for.insert(part);
    n.group = o.group;
}

bool choose_parts(std::span<const build::EnginePart> parts, std::vector<std::string> names, PartChoice& out, std::string& error) {
    out = {};
    const bool all = names.empty();
    for (const build::EnginePart& p : parts) {
        if (all ? p.installed : std::erase(names, p.name) == 0) continue;
        out.names.push_back(p.name);
        out.download += p.download;
    }
    if (!names.empty()) error = "this engine has no part " + names.front() + ": engine.part.list names them";
    else if (out.names.empty()) error = "this engine holds all its parts; one named in names is fetched again, which mends a damaged one";
    return names.empty() && !out.names.empty();
}

void link_engine_part_commands() noexcept {}

}  // namespace jage::editor

JAGE_EDITOR_SESSION_HOOK(.name = "engine-parts", .tick = &jage::editor::ask_for_parts);
JAGE_EDITOR_COMMAND("engine.part.list", "List Engine Parts", "Tools", "", "the parts of the engine this editor runs from, which are fetched when something needs them, with their download sizes (jage engine part list)", jage::editor::kNone, &jage::editor::part_list, false, false, false, None);
JAGE_EDITOR_COMMAND("engine.part.install", "Install Engine Parts", "Tools", "", "fetches parts this engine lacks as an operation with progress and Cancel; an interrupted download continues (jage engine part install <part>)", jage::editor::kInstall, &jage::editor::part_install, false, false, false, None);
JAGE_EDITOR_COMMAND("engine.part.remove", "Remove Engine Part", "Tools", "", "removes a part's files from the engine this editor runs from; what needs it fetches it again (jage engine part remove <part>)", jage::editor::kRemove, &jage::editor::part_remove, false, false, false, None);
