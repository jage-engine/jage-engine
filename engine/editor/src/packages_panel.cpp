// The Packages page and the package.* editor commands over jage package (manual 14, "Packages"; manual 45).
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/packages.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/commands.hpp"
#include "editor_code.hpp"
#include "jage/editor/held_read.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string package_text(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
const Array& package_array(const Value& v, std::string_view key) {
    static const Array kNone;
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::Array ? x->as_array() : kNone;
}

// A parameter given as one text or an array of texts.
bool package_texts(const CommandArgs& a, std::string_view key, std::vector<std::string>& out, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr || v->is_null()) return true;
    if (v->type() == Type::String) {
        if (!v->as_string().empty()) out.push_back(v->as_string());
        return true;
    }
    if (v->type() != Type::Array) { error = std::string(key) + ": a text or an array of texts"; return false; }
    for (const Value& x : v->as_array()) {
        if (x.type() != Type::String || x.as_string().empty()) { error = std::string(key) + ": an array of texts"; return false; }
        out.push_back(x.as_string());
    }
    return true;
}

// Each text of `files` is a path read, checked in place.
bool package_files_read(const Session& s, std::string_view key, std::vector<std::string>& files, std::string& error) {
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::string given = files[i];
        if (!caller_path(s, std::string(key) + "[" + std::to_string(i) + "]", given, Reach::Read, files[i], error)) return false;
    }
    return true;
}
// A package argument names a package, an archive or a folder: an archive by its ending, a folder by a root or a separator are paths.
bool package_argument(const Session& s, std::string_view key, std::string& value, Reach reach, std::string& error) {
    if (!platform::is_absolute(value) && !build::package_archive_name(value) && value.find_first_of("/\\") == std::string::npos) return true;
    const std::string given = value;
    return caller_path(s, key, given, reach, value, error);
}

bool configured_feed(std::string_view from) {
    std::vector<build::FeedSource> sources;
    std::string error;
    return build::read_feed_sources(build::export_home(), sources, error) && std::any_of(sources.begin(), sources.end(), [from](const build::FeedSource& f) { return f.name == from; });
}
// The feed options jage package takes on the commands that read feeds; a configured feed's name or a URL stays as given, a folder is checked.
bool package_feed_options(const Session& s, const CommandArgs& a, std::vector<std::string>& args, std::string& error) {
    std::vector<std::string> from, keys;
    if (!package_texts(a, "from", from, error) || !package_texts(a, "key_file", keys, error) || !package_texts(a, "key_files", keys, error)) return false;
    for (std::size_t i = 0; i < from.size(); ++i)
        if (!build::is_feed_url(from[i]) && (platform::is_absolute(from[i]) || !configured_feed(from[i]))) {
            const std::string given = from[i];
            if (!caller_path(s, "from[" + std::to_string(i) + "]", given, Reach::Read, from[i], error)) return false;
        }
    if (!package_files_read(s, "key_file", keys, error)) return false;
    for (const std::string& f : from) { args.emplace_back("--from"); args.push_back(f); }
    if (std::string token = a.str("token_file"); !token.empty()) {
        if (const std::string given = token; !caller_path(s, "token_file", given, Reach::Read, token, error)) return false;
        args.emplace_back("--token-file");
        args.push_back(std::move(token));
    }
    if (const std::string p = a.str("pin"); !p.empty()) { args.emplace_back("--pin"); args.push_back(p); }
    for (const std::string& k : keys) { args.emplace_back("--key-file"); args.push_back(k); }
    return true;
}
// --timeout of the commands that only read feeds: the run's one bound over every feed, whole seconds 1 to 3600 as the command takes them.
bool package_timeout_arg(const CommandArgs& a, std::vector<std::string>& args, std::string& error) {
    if (a.get("timeout") == nullptr) return true;
    std::uint64_t seconds = 0;
    if (!a.whole("timeout", 0, 1, 3600, seconds, error)) return false;
    args.insert(args.end(), {"--timeout", std::to_string(seconds)});
    return true;
}
void package_project_args(const Session& s, std::vector<std::string>& args) {
    if (!s.has_project()) return;
    args.emplace_back("--project");
    args.push_back(s.project_folder());
}

constexpr std::string_view kWriteJob = "package-write", kSearchJob = "package-search", kInfoJob = "package-info", kOutdatedJob = "package-outdated";

// The reading subcommands run in this process through the CLI's own function and give its --json object.
CommandResult run_package_in_process(const std::vector<std::string>& args) {
    Value out;
    std::string sentence;
    const int code = build::package_command_json(args, out, sentence);
    if (code == 0) return CommandResult::success(std::move(out));
    return CommandResult::fail(sentence.empty() ? "jage package " + args.front() + " ended with exit code " + std::to_string(code) : sentence);
}

// A read on a worker: `done` gets its answer on the main thread, in the tick after it ended.
using PackageReadDone = std::function<void(Session&, CommandResult)>;
bool start_package_read(Session& s, std::string_view key, std::string title, std::vector<std::string> args, PackageReadDone done, std::string& error) {
    auto out = std::make_shared<CommandResult>();
    return s.start_background(key, std::move(title), [out, args = std::move(args)] { *out = run_package_in_process(args); },
                              [out, done = std::move(done)](Session& session) { done(session, std::move(*out)); }, error);
}

// search, outdated and info read the feeds: in place without a frame loop, else on a worker with the answer in the console
CommandResult read_package_feeds(Session& s, std::string_view key, std::string title, std::vector<std::string> args) {
    if (!s.frame_loop) return run_package_in_process(args);
    std::string error;
    const PackageReadDone done = [title](Session& session, const CommandResult& r) {
        if (r.ok) session.log(core::Severity::Info, "packages", title + ": " + core::json::write(r.value));
        else session.log(core::Severity::Error, "packages", title + ": " + r.error);
    };
    if (!start_package_read(s, key, title, std::move(args), done, error)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"background", Value(std::string(key))}}));
}

// One package change at a time: an operation of the group package, or a remove, link or unlink running off the UI thread.
std::string package_group_busy(Session& s) {
    for (const platform::OperationState& o : s.operations().list())
        if (o.group == "package" && o.stage == platform::OperationState::Stage::Running) return "the package operation \"" + o.title + "\" is running: wait for it or cancel it";
    for (const Session::BackgroundProgress& b : s.background())
        if (b.key == kWriteJob) return "the package operation \"" + b.title + "\" is running: wait for it";
    return {};
}

// project.json and the lock as they are on disk: what a package command that ended may have changed
std::string package_files(const std::string& project) {
    std::string rows, lock;
    (void)platform::read_text(platform::join(project, "project.json"), rows);
    (void)platform::read_text(platform::join(project, std::string(assets::kPackageLockFile)), lock);
    return rows + "\n" + lock;
}
// However a package command ended: the packages mount again when it succeeded or changed a project file, else the list is read again.
void package_change_ended(Session& s, const std::string& project, const std::string& before, bool succeeded) {
    if (s.project_folder() != project) return;
    if (succeeded || package_files(project) != before) s.reload_packages();
    else s.refresh_package_list();
}

// A child's --json answer; a refusal is the last line it printed, a usage error the first.
CommandResult package_child(const std::string& program, const std::vector<std::string>& args) {
    const std::vector<std::string_view> views(args.begin(), args.end());
    platform::ProcessResult r;
    if (!platform::run_process(platform::ProgramClass::Engine, program, views, r)) return CommandResult::fail("cannot start " + program);
    if (r.exit_code != 0) {
        std::vector<std::string> lines;
        for (std::size_t from = 0; from <= r.stdout_text.size();) {
            const std::size_t to = std::min(r.stdout_text.find('\n', from), r.stdout_text.size());
            std::string line = r.stdout_text.substr(from, to - from);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) lines.push_back(std::move(line));
            from = to + 1;
        }
        if (lines.empty()) return CommandResult::fail("jage package " + args[1] + " ended with exit code " + std::to_string(r.exit_code));
        return CommandResult::fail(r.exit_code == 2 ? lines.front() : lines.back());
    }
    Value out;
    core::json::ParseError perr;
    if (!core::json::parse(r.stdout_text, out, perr)) return CommandResult::fail("jage package " + args[1] + " answered no JSON: " + perr.message);
    return CommandResult::success(std::move(out));
}

// remove, link and unlink write the project: a child jage package --json, as a terminal beside the editor runs it; with a frame loop off the UI thread.
CommandResult run_package_child(Session& s, std::string title, std::vector<std::string> args) {
    if (const std::string busy = package_group_busy(s); !busy.empty()) return CommandResult::fail(busy);
    std::string program, error;
    if (!s.tool_program(program, error)) return CommandResult::fail(error);
    args.insert(args.begin(), "package");
    args.emplace_back("--json");
    const std::string project = s.project_folder(), before = package_files(project);
    if (!s.frame_loop) {
        CommandResult r = package_child(program, args);
        package_change_ended(s, project, before, r.ok);
        return r;
    }
    auto out = std::make_shared<CommandResult>();
    s.package_error.clear();
    const bool started = s.start_background(
        kWriteJob, title, [out, program, args] { *out = package_child(program, args); },
        [out, project, before, title](Session& session) {
            if (!out->ok) {
                session.package_error = title + ": " + out->error;
                session.log(core::Severity::Error, "packages", session.package_error);
            }
            package_change_ended(session, project, before, out->ok);
        },
        error);
    if (!started) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"background", Value(std::string(kWriteJob))}}));
}

// add, update, resolve, restore and remove install: an operation of the group package; once it ended, however, the page and the assets follow.
// Cancel closes the records, so the child stops itself at its next step, never killed; from its step write on Cancel is refused.
CommandResult start_package_operation(Session& s, const CommandArgs& a, std::string title, std::vector<std::string> args) {
    if (const std::string busy = package_group_busy(s); !busy.empty()) return CommandResult::fail(busy);
    std::string program, error;
    if (!s.tool_program(program, error)) return CommandResult::fail(error);
    args.insert(args.begin(), "package");
    const platform::OperationDesc desc{std::move(title), platform::ProgramClass::Engine, std::move(program), std::move(args), "package"};
    const std::string project = s.project_folder(), before = package_files(project);
    return start_operation(s, desc, a.flag("wait"), [project, before](Session& session, const platform::OperationState& o) {
        package_change_ended(session, project, before, o.stage == platform::OperationState::Stage::Succeeded);
    }, platform::OperationStop{true, 0, "write"});
}

// A git source's host for a title: never its user, path or query.
std::string git_host(std::string_view url) {
    if (const std::size_t scheme = url.find("://"); scheme != std::string_view::npos) url.remove_prefix(scheme + 3);
    url = url.substr(0, url.find_first_of("/?#"));
    if (const std::size_t at = url.rfind('@'); at != std::string_view::npos) url.remove_prefix(at + 1);
    return std::string(url.substr(0, url.find(':')));
}

CommandResult package_list(Session& s, const CommandArgs&) {
    std::vector<std::string> args{"list"};
    package_project_args(s, args);
    return run_package_in_process(args);
}

CommandResult package_search(Session& s, const CommandArgs& a) {
    std::vector<std::string> args{"search"};
    if (const std::string text = a.str("text"); !text.empty()) args.push_back(text);
    if (a.flag("all_engines")) args.emplace_back("--all-engines");
    std::string error;
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (!package_timeout_arg(a, args, error)) return CommandResult::fail(error);
    package_project_args(s, args);
    return read_package_feeds(s, kSearchJob, "Search the package feeds", std::move(args));
}

CommandResult package_info(Session& s, const CommandArgs& a) {
    const std::string what = a.str("package");
    if (what.empty()) return CommandResult::fail("package.info needs package: a name, a name@version, an archive or a package folder");
    std::string target = what, error;
    if (!package_argument(s, "package", target, Reach::Read, error)) return CommandResult::fail(error);
    std::vector<std::string> args{"info", target};
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (!package_timeout_arg(a, args, error)) return CommandResult::fail(error);
    package_project_args(s, args);
    return read_package_feeds(s, kInfoJob, "Package info " + what, std::move(args));
}

CommandResult package_outdated(Session& s, const CommandArgs& a) {
    std::vector<std::string> args{"outdated"};
    std::string error;
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (!package_timeout_arg(a, args, error)) return CommandResult::fail(error);
    package_project_args(s, args);
    return read_package_feeds(s, kOutdatedJob, "Outdated packages", std::move(args));
}

CommandResult package_verify(Session& s, const CommandArgs& a) {
    std::vector<std::string> args{"verify"};
    std::string error;
    if (std::string name = a.str("name"); !name.empty()) {
        if (!package_argument(s, "name", name, Reach::Read, error)) return CommandResult::fail(error);
        args.push_back(std::move(name));
    }
    std::vector<std::string> keys;
    if (!package_texts(a, "key_file", keys, error) || !package_texts(a, "key_files", keys, error) || !package_files_read(s, "key_file", keys, error)) return CommandResult::fail(error);
    for (const std::string& k : keys) args.insert(args.end(), {"--key-file", k});
    package_project_args(s, args);
    return run_package_in_process(args);
}

CommandResult package_add(Session& s, const CommandArgs& a) {
    const std::string what = a.str("package"), git = a.str("git");
    if (what.empty() == git.empty()) return CommandResult::fail("package.add takes package (a name, a name@version, a name@from..below or a folder) or git, one of them");
    std::vector<std::string> args{"add"};
    std::string error;
    if (!git.empty()) {
        std::string source = git;
        if (core::mcp_call() && platform::is_file_url(git)) {
            std::string opened, folder;
            if (!platform::file_url_path(git, opened, error)) return CommandResult::fail("git: " + error);
            if (!caller_path(s, "git", opened, Reach::Read, folder, error)) return CommandResult::fail(error);
            if (folder != opened) source = platform::file_url(folder);
        }
        args.insert(args.end(), {"--git", source});
        if (const std::string rev = a.str("rev"); !rev.empty()) args.insert(args.end(), {"--rev", rev});
        if (const std::string sub = a.str("subfolder"); !sub.empty()) args.insert(args.end(), {"--subfolder", sub});
    } else {
        std::string target = what;
        if (!package_argument(s, "package", target, Reach::Read, error)) return CommandResult::fail(error);
        args.push_back(std::move(target));
    }
    if (const std::string prefix = a.str("prefix"); !prefix.empty()) args.insert(args.end(), {"--prefix", prefix});
    std::vector<std::string> overrides;
    if (!package_texts(a, "overrides", overrides, error) || !package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    for (const std::string& o : overrides) args.insert(args.end(), {"--override", o});
    if (a.flag("dry_run")) args.emplace_back("--dry-run");
    package_project_args(s, args);
    const std::string host = git.empty() ? std::string() : git_host(git);
    const std::string title = !git.empty() ? (host.empty() ? std::string("Add package from a git repository on this machine") : "Add package from git at " + host) : "Add package " + what;
    return start_package_operation(s, a, title, std::move(args));
}

CommandResult package_update(Session& s, const CommandArgs& a) {
    std::vector<std::string> names;
    std::string error;
    if (!package_texts(a, "names", names, error)) return CommandResult::fail(error);
    std::vector<std::string> args{"update"};
    args.insert(args.end(), names.begin(), names.end());
    if (const std::string to = a.str("to"); !to.empty()) args.insert(args.end(), {"--to", to});
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (a.flag("dry_run")) args.emplace_back("--dry-run");
    package_project_args(s, args);
    std::string title = "Update packages";
    for (const std::string& n : names) title += " " + n;
    return start_package_operation(s, a, std::move(title), std::move(args));
}

CommandResult package_resolve(Session& s, const CommandArgs& a) {
    std::vector<std::string> args{"resolve"};
    std::string error;
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (a.flag("dry_run")) args.emplace_back("--dry-run");
    package_project_args(s, args);
    return start_package_operation(s, a, "Resolve packages", std::move(args));
}

CommandResult package_restore(Session& s, const CommandArgs& a) {
    std::vector<std::string> args{"restore"};
    std::string error;
    if (!package_feed_options(s, a, args, error)) return CommandResult::fail(error);
    if (a.flag("offline")) args.emplace_back("--offline");
    package_project_args(s, args);
    return start_package_operation(s, a, "Restore packages", std::move(args));
}

CommandResult package_remove(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name");
    if (name.empty()) return CommandResult::fail("package.remove needs name");
    std::vector<std::string> args{"remove", name};
    package_project_args(s, args);
    if (a.flag("dry_run")) {
        args.emplace_back("--dry-run");
        return run_package_child(s, "Remove package " + name, std::move(args));
    }
    return start_package_operation(s, a, "Remove package " + name, std::move(args));
}

CommandResult package_link(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name"), given = a.str("folder");
    if (name.empty() || given.empty()) return CommandResult::fail("package.link needs name and folder");
    std::string folder, error;
    if (!caller_path(s, "folder", given, Reach::Read, folder, error)) return CommandResult::fail(error);
    std::vector<std::string> args{"link", name, folder};
    package_project_args(s, args);
    return run_package_child(s, "Link package " + name, std::move(args));
}

CommandResult package_unlink(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name");
    if (name.empty()) return CommandResult::fail("package.unlink needs name");
    std::vector<std::string> args{"unlink", name};
    package_project_args(s, args);
    return run_package_child(s, "Unlink package " + name, std::move(args));
}

#define JAGE_PACKAGE_FEED_PARAMS                                                                                                                     \
    {"from", "array", "feeds read beside the configured ones: a configured feed's name, a folder or a feed service's URL"},                            \
        {"token_file", "string", "the access token's file for a from URL, else JAGE_EXPORT_TOKEN"}, {"pin", "string", "the service certificate's SHA-256 for a from URL"}, \
        {"key_file", "string", "a vendor class's key file"}, {"key_files", "array", "vendor classes' key files, each for its own class"}
#define JAGE_PACKAGE_TIMEOUT_PARAM {"timeout", "number", "whole seconds for the run over every feed, 1 to 3600 (60 by default); a feed service not answered by then is named not reachable"}
#define JAGE_PACKAGE_WAIT_PARAM {"wait", "bool", "block until the operation ended and return its state with the result; without a frame loop it always waits"}

constexpr CommandParam kSearch[] = {{"text", "string", "matched against name, display name and description, ASCII case folded"}, {"all_engines", "bool", "also packages with no version this engine takes"}, JAGE_PACKAGE_TIMEOUT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kInfo[] = {{"package", "string", "a package name with @version, an archive or a package folder", true}, JAGE_PACKAGE_TIMEOUT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kOutdated[] = {JAGE_PACKAGE_TIMEOUT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kVerify[] = {{"name", "string", "one package of the lock, an archive or a package folder; every feed and git package of the lock by default"},
                                    {"key_file", "string", "a vendor class's key file for an archive"}, {"key_files", "array", "vendor classes' key files, each for its own class"}};
constexpr CommandParam kAdd[] = {{"package", "string", "a name with @version or @from..below, or a folder relative to the project"}, {"git", "string", "a git source's URL instead of package"},
                                 {"rev", "string", "the git revision"}, {"subfolder", "string", "the package's folder in the git repository"}, {"prefix", "string", "the asset prefix"},
                                 {"overrides", "array", "game paths below the prefix that override the package's"}, {"dry_run", "bool", "resolve and write nothing"}, JAGE_PACKAGE_WAIT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kUpdate[] = {{"names", "array", "the packages to update; every range and git row and every feed package of the lock by default"}, {"to", "string", "the one version a named feed row takes"},
                                    {"dry_run", "bool", "resolve and write nothing"}, JAGE_PACKAGE_WAIT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kResolve[] = {{"dry_run", "bool", "resolve and write nothing"}, JAGE_PACKAGE_WAIT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kRestore[] = {{"offline", "bool", "install from the store and the downloads only"}, JAGE_PACKAGE_WAIT_PARAM, JAGE_PACKAGE_FEED_PARAMS};
constexpr CommandParam kRemove[] = {{"name", "string", "the dependency to remove", true}, {"dry_run", "bool", "resolve and write nothing"}, JAGE_PACKAGE_WAIT_PARAM};
constexpr CommandParam kLink[] = {{"name", "string", "a package of the lock", true}, {"folder", "string", "the folder on this machine, relative to the project or absolute", true}};
constexpr CommandParam kUnlink[] = {{"name", "string", "the linked package", true}};

// The open's prompt: shown while the project is open without the packages the reader refused and nobody answered it.
void package_open_prompt(Session& s, ui::Element& root, const Value& listed, std::string& action_error) {
    if (s.package_refusal().empty() || s.package_prompt_dismissed) return;
    ui::Element& box = add_child(root, "VisualElement", "packages-open", "jage-panelbar");
    add_child(box, "Label", "packages-open-text", "jage-console--warning jage-grow", "The project is open without its packages: " + s.package_refusal());
    const std::string lock = package_text(listed, "lock");
    ui::Element& resolve = add_child(box, "Button", "packages-open-resolve", "", "Resolve and restore packages");
    resolve.on_click = [&s, &action_error, lock](ui::Element&) {
        const CommandResult r = s.run(lock == "current" ? "package.restore" : "package.resolve");
        action_error = r.ok ? std::string() : r.error;
        if (r.ok) s.package_prompt_dismissed = true;
        s.touch("packages");
    };
    ui::Element& without = add_child(box, "Button", "packages-open-without", "", "Open without them");
    without.on_click = [&s](ui::Element&) {
        s.package_prompt_dismissed = true;
        s.touch("packages");
    };
}

// What the page read from the feeds: filled in a read's finish on the main thread, so a page built again meanwhile keeps it.
struct FeedReads {
    std::uint64_t search_generation = 0, versions_generation = 0;
    Value search;                                        // null: not read since Check feeds
    std::map<std::string, Value, std::less<>> versions;  // package.info by name, per package
};

std::string size_text(std::uint64_t bytes) {
    char text[40];
    if (bytes < 1024) std::snprintf(text, sizeof text, "%llu bytes", static_cast<unsigned long long>(bytes));
    else if (bytes < 1024ull * 1024) std::snprintf(text, sizeof text, "%.1f KiB", static_cast<double>(bytes) / 1024.0);
    else if (bytes < 1024ull * 1024 * 1024) std::snprintf(text, sizeof text, "%.1f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    else std::snprintf(text, sizeof text, "%.1f GiB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    return text;
}

// A package's parts with counts and sizes: a store entry's from its manifest, a source folder's counted here.
bool package_parts(const std::string& folder, const std::string& source, build::PackageParts& parts, std::string& why) {
    parts = build::PackageParts{};
    if (source == "feed") {
        std::string text;
        build::PackageManifest m;
        if (!platform::read_text(platform::join(folder, std::string(build::kArchiveNames.manifest)), text)) { why = folder + " holds no manifest"; return false; }
        if (!build::read_package_manifest(text, m, why)) return false;
        parts = std::move(m.parts);
        return true;
    }
    assets::PackageDescriptor d;
    if (!assets::read_package_descriptor(folder, d, why)) return false;
    parts.content = d.parts;
    std::vector<std::string> queued;
    if (!d.assets.empty()) queued.push_back(platform::join(folder, d.assets));
    while (!queued.empty()) {
        const std::string at = std::move(queued.back());
        queued.pop_back();
        std::vector<platform::FileInfo> entries;
        if (!platform::list_directory(at, entries)) continue;
        for (const platform::FileInfo& e : entries) {
            if (e.link) continue;
            if (e.directory) queued.push_back(platform::join(at, e.name));
            else { ++parts.assets; parts.asset_bytes += e.size; }
        }
    }
    std::string text;
    Value doc;
    core::json::ParseError perr;
    if (platform::read_text(platform::join(folder, "package.json"), text) && core::json::parse(text, doc, perr))
        for (const std::string_view member : {std::string_view("native_libraries"), std::string_view("modules")})
            if (const Value* v = doc.find(member); v != nullptr && v->type() == Type::Object)
                for (const auto& entry : v->as_object()) parts.native.push_back(entry.first);
    std::ranges::sort(parts.native);
    parts.native.erase(std::unique(parts.native.begin(), parts.native.end()), parts.native.end());
    return true;
}

std::string joined(const std::vector<std::string>& list) {
    std::string out;
    for (const std::string& x : list) out += (out.empty() ? "" : ", ") + x;
    return out;
}

class PackagesPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "packages"; }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project: open one to see its packages"); return; }
        if (s.project_revision() != project_key_) {
            project_key_ = s.project_revision();
            forget_feeds();
            selected_.clear();
        }
        read_list(s);
        package_open_prompt(s, root, list_, action_error_);
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "packages-lock", "jage-grow", lock_line());
        ui::Element& check = add_child(bar, "Button", "packages-check", "", "Check feeds");
        check.on_click = [this](ui::Element&) { forget_feeds(); feeds_checked_ = true; dirty = true; };
        ui::Element& refresh = add_child(bar, "Button", "packages-refresh", "", "Refresh");
        refresh.on_click = [this](ui::Element&) { list_key_ = {}; forget_feeds(); dirty = true; };
        if (!action_error_.empty()) add_child(root, "Label", "packages-action-error", "jage-console--error", action_error_);
        show_operations(s, root);
        if (const Value* e = list_.find("error")) { add_child(root, "Label", "packages-error", "jage-console--error", e->as_string()); return; }
        // below the toolbar the page scrolls: a long closure, the detail and the Available rows all stay reachable
        ui::Element& page = add_child(root, "ScrollView", "packages-page", "jage-grow");
        const auto& code = editor_code(s);
        const auto& tools = code.installed;
        if (!code.package_notice.empty()) add_child(page, "Label", "", "jage-hint", code.package_notice);
        if (!tools.error.empty()) add_child(page, "Label", "", "jage-console--error", tools.error);
        if (!tools.required.empty() || !tools.packages.empty()) add_child(page, "Label", "", "jage-title", "Editor tools for this user");
        for (const auto& r : tools.required) {
            auto& row = add_child(page, "VisualElement", "", "jage-row");
            const auto need = r.problem.empty() ? r.name + " " + r.installed : r.problem;
            add_child(row, "Label", "extension-need-" + r.name, "jage-grow", need + " - " + r.purpose);
            if (r.problem.empty()) continue;
            auto& install = add_child(row, "Button", "extension-install-" + r.name, "", "Install " + r.version);
            install.set_attribute("tooltip", r.install() + ". Reopen the project to use the tools.");
            install.on_click = [this, &s, name = r.name, version = r.version](ui::Element&) {
                act(s, "extension.install", Value(Object{{"name", Value(name)}, {"version", Value(version)}}));
            };
        }
        for (const auto& tool : tools.packages) {
            if (tool.version.empty()) continue;
            auto& row = add_child(page, "VisualElement", "", "jage-row");
            add_child(row, "Label", "extension-version-" + tool.name, "jage-grow", tool.name + " " + tool.version +
                      (tool.signing == "development" ? " - signed with the development key" : "") + (tool.bytes.empty() ? " - reopen to use" : ""));
            auto& remove = add_child(row, "Button", "extension-remove-" + tool.name, "", "Remove");
            remove.on_click = [this, &s, name = tool.name](ui::Element&) {
                act(s, "extension.remove", Value(Object{{"name", Value(name)}}));
            };
        }
        show_banner(s, page);
        show_project(page);
        show_detail(s, page);
        show_available(s, page);
    }

private:
    // the list is local and read again when the project or its packages changed
    void read_list(Session& s) {
        const std::pair<std::uint64_t, std::uint64_t> key{s.project_revision(), s.packages_revision()};
        if (key == list_key_ && !list_.is_null()) return;
        list_key_ = key;
        const CommandResult r = s.run("package.list");
        list_ = r.ok ? r.value : Value(Object{{"error", Value(r.error)}});
    }
    // what the feeds said goes; reads still running land nowhere
    void forget_reads() {
        ++reads_->search_generation;
        ++reads_->versions_generation;
        reads_->search = Value();
        reads_->versions.clear();
    }
    void forget_feeds() {
        forget_reads();
        feeds_checked_ = false;
        chosen_ = {};
    }
    std::string lock_line() const {
        const std::string lock = package_text(list_, "lock");
        if (lock.empty()) return "Packages";
        const std::string reason = package_text(list_, "stale_reason");
        return "Packages, lock " + lock + (reason.empty() ? std::string() : ": " + reason);
    }
    void act(Session& s, std::string_view command, const Value& params) {
        s.package_error.clear();
        const CommandResult r = s.run(command, params);
        action_error_ = r.ok ? std::string() : r.error;
        if (!r.ok) s.log(core::Severity::Error, "packages", r.error);
        dirty = true;
    }
    Value with_feeds(Object o) const {
        Array keys;
        for (const std::string& k : key_files_) keys.emplace_back(k);
        Value v(std::move(o));
        v.set("key_files", Value(std::move(keys)));
        return v;
    }
    // the arguments of a page's own feed read: the key files given on the page and this project
    std::vector<std::string> page_args(const Session& s, std::vector<std::string> args) const {
        for (const std::string& k : key_files_) args.insert(args.end(), {"--key-file", k});
        package_project_args(s, args);
        return args;
    }
    // A feed read off the UI thread; its answer lands here unless Check feeds, Refresh, a key or another search came after it.
    void read_feeds(Session& s, std::string_view key, std::string title, std::vector<std::string> args, bool search, const std::string& name = {}) {
        if (s.background_running(key)) return;  // this read starts in the build after the running one ended
        const std::shared_ptr<FeedReads> reads = reads_;
        const std::uint64_t generation = search ? reads->search_generation : reads->versions_generation;
        const auto store = [reads, search, name](Value v) {
            if (search) reads->search = std::move(v);
            else reads->versions[name] = std::move(v);
        };
        const PackageReadDone done = [reads, generation, search, store](Session& session, CommandResult r) {
            if ((search ? reads->search_generation : reads->versions_generation) == generation) store(r.ok ? std::move(r.value) : Value(Object{{"error", Value(r.error)}}));
            session.touch("packages");
        };
        std::string error;
        if (!start_package_read(s, key, std::move(title), std::move(args), done, error)) store(Value(Object{{"error", Value(error)}}));
    }

    // the package operations with their step, bytes and a Cancel; a remove, link or unlink while it runs; the last one that failed keeps its error here
    void show_operations(Session& s, ui::Element& root) {
        const std::vector<platform::OperationState> all = s.operations().list();
        for (const platform::OperationState& o : all) {
            if (o.group != "package") continue;
            const std::string id = std::to_string(o.id);
            if (o.stage == platform::OperationState::Stage::Running) {
                ui::Element& row = add_child(root, "VisualElement", "packages-operation-" + id, "jage-row");
                std::string step = o.title + (o.step.empty() ? std::string() : ": " + o.step);
                if (o.total > 0) step += " " + std::to_string(o.done * 100 / o.total) + " %";
                add_child(row, "Label", "packages-operation-step-" + id, "jage-grow", step);
                if (!o.cancellable || o.stopping) {
                    add_child(row, "Label", (o.stopping ? "packages-stopping-" : "packages-committing-") + id, "jage-hint", o.stopping ? "cancelling at its next step" : "writing, cannot be cancelled");
                    continue;
                }
                ui::Element& cancel = add_child(row, "Button", "packages-cancel-" + id, "", "Cancel");
                cancel.on_click = [&s, this, id = o.id](ui::Element&) { act(s, "operation.cancel", Value(Object{{"id", Value(id)}})); };
            }
        }
        const auto last = std::find_if(all.rbegin(), all.rend(), [](const platform::OperationState& o) { return o.group == "package" && o.stage != platform::OperationState::Stage::Running; });
        if (last != all.rend() && last->stage != platform::OperationState::Stage::Succeeded)
            add_child(root, "Label", "packages-operation-error", "jage-console--error", last->title + ": " + (last->error.empty() ? std::string(platform::stage_name(last->stage)) : last->error));
        for (const Session::BackgroundProgress& b : s.background())
            if (b.key == kWriteJob) add_child(root, "Label", "packages-writing", "jage-hint", b.title + ": running");
        if (!s.package_error.empty()) add_child(root, "Label", "packages-write-error", "jage-console--error", s.package_error);
    }

    // Resolve for a stale or missing lock, Restore for a package the store lacks; migrate stays a commit of its own from the CLI
    void show_banner(Session& s, ui::Element& root) {
        const std::string lock = package_text(list_, "lock");
        const auto& rows = package_array(list_, "packages");
        const bool missing = std::any_of(rows.begin(), rows.end(), [](const Value& p) { return package_text(p, "state") == "missing"; });
        if (lock == "legacy") { add_child(root, "Label", "packages-banner", "jage-hint", "project.json declares packages rows: jage package migrate moves them into dependencies, in a commit of its own"); return; }
        if (lock == "stale" || lock == "missing") {
            ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
            add_child(bar, "Label", "packages-banner", "jage-console--warning jage-grow", "The lock is " + lock + ": resolve writes it from the dependencies");
            ui::Element& resolve = add_child(bar, "Button", "packages-resolve", "", "Resolve");
            resolve.on_click = [&s, this](ui::Element&) { act(s, "package.resolve", with_feeds({})); };
        } else if (missing) {
            ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
            add_child(bar, "Label", "packages-banner", "jage-console--warning jage-grow", "A package of the lock is not installed: restore installs what the lock names");
            ui::Element& restore = add_child(bar, "Button", "packages-restore", "", "Restore");
            restore.on_click = [&s, this](ui::Element&) { act(s, "package.restore", with_feeds({})); };
        }
    }

    // the closure: direct packages first, then the transitive ones indented under what requires them
    void show_project(ui::Element& root) {
        const auto& rows = package_array(list_, "packages");
        add_child(root, "Label", "", "jage-title", "In project");
        if (rows.empty()) { add_child(root, "Label", "packages-none", "jage-hint", "The project uses no packages: Check feeds lists what the feeds offer"); return; }
        ui::Element& list = add_child(root, "VisualElement", "packages-list", "");
        for (const bool direct : {true, false})
            for (const Value& p : rows) {
                const Value* d = p.find("direct");
                if ((d != nullptr && d->as_bool()) != direct) continue;
                const std::string name = package_text(p, "name");
                ui::Element& row = add_child(list, "VisualElement", "packages-row-" + name, std::string("jage-row jage-selectable") + (direct ? "" : " jage-row--nested") + (name == selected_ ? " jage-row--selected" : ""));
                row.on_click = [this, name](ui::Element&) { selected_ = name; chosen_ = {}; verified_.clear(); dirty = true; };
                const std::string shown = package_text(p, "display_name").empty() ? name : package_text(p, "display_name") + " (" + name + ")";
                add_child(row, "Label", "", "jage-row__name jage-grow", shown + " " + package_text(p, "version"));
                add_child(row, "Label", "packages-badge-" + name, "jage-meta", package_badge(p));
                const std::string package_state = package_text(p, "state");
                add_child(row, "Label", "packages-state-" + name, package_state == "ok" ? "jage-dim" : "jage-console--warning", package_state);
                if (!direct) {
                    std::string by;
                    for (const Value& n : package_array(p, "dependents")) by += (by.empty() ? "" : ", ") + n.as_string();
                    add_child(row, "Label", "", "jage-meta", "required by " + by);
                }
            }
        std::size_t i = 0;
        for (const Value& n : package_array(list_, "notes")) add_child(root, "Label", "packages-note-" + std::to_string(i++), "jage-dim", n.as_string());
    }
    static std::string package_badge(const Value& p) {
        const std::string source = package_text(p, "source"), signing = package_text(p, "signing"), package_state = package_text(p, "state");
        std::string b = package_state == "linked" ? "linked" : source == "feed" ? package_text(p, "class") : source;
        if (signing == "unsigned" || signing == "development") b += ", " + signing;
        return b;
    }

    void show_detail(Session& s, ui::Element& root) {
        const auto& rows = package_array(list_, "packages");
        const auto at = std::find_if(rows.begin(), rows.end(), [&](const Value& p) { return package_text(p, "name") == selected_; });
        if (at == rows.end()) return;
        const Value& p = *at;
        const std::string name = package_text(p, "name"), source = package_text(p, "source"), package_state = package_text(p, "state"), locked = package_text(p, "version");
        ui::Element& box = add_child(root, "VisualElement", "packages-detail", "");
        add_child(box, "Label", "", "jage-title", name + " " + locked);
        // what the descriptor and the lock row say, read here without a network
        std::string folder, cmake_module;
        assets::ProjectPackages declared;
        std::string why;
        if (assets::read_project_packages(s.project_folder(), declared, why) && declared.has_lock)
            if (const assets::LockedPackage* l = assets::locked_package(declared.lock, name)) {
                assets::PackageDescriptor d;
                folder = assets::locked_package_folder(s.project_folder(), *l);
                cmake_module = l->cmake_module;
                const bool read = !folder.empty() && assets::read_package_descriptor(folder, d, why, l->source == "feed" ? assets::DescriptorRead::StoreEntry : assets::DescriptorRead::Source);
                if (read && !d.description.empty()) add_child(box, "Label", "packages-description", "", d.description);
                if (read) add_child(box, "Label", "packages-licence", "jage-dim", "licence " + d.licence);
                const assets::PackageRange engine = l->has_engine ? l->engine : d.engine;
                if (l->has_engine || d.has_engine) add_child(box, "Label", "packages-engine", "jage-dim", "engine " + assets::range_text(engine));
                if (!l->abi_layouts.empty()) add_child(box, "Label", "packages-layouts", "jage-dim", "layouts " + joined(l->abi_layouts));
                if (l->source == "git") add_child(box, "Label", "packages-git", "jage-dim", l->git + (l->rev.empty() ? std::string() : " at " + l->rev) + (l->commit.empty() ? std::string() : ", commit " + l->commit));
            }
        if (source == "path" || source == "legacy") add_child(box, "Label", "packages-folder", "jage-dim", "folder " + package_text(p, "location"));
        else if (source == "feed") add_child(box, "Label", "packages-feed", "jage-dim", "feed " + (package_text(p, "location").empty() ? std::string("outside the repository") : package_text(p, "location")));
        std::string deps, by;
        for (const Value& d : package_array(p, "dependencies")) deps += (deps.empty() ? "" : ", ") + package_text(d, "name") + " " + package_text(*d.find("range"), "from") + ".." + package_text(*d.find("range"), "below");
        for (const Value& x : package_array(p, "dependents")) by += (by.empty() ? "" : ", ") + x.as_string();
        add_child(box, "Label", "packages-dependencies", "jage-dim", "depends on " + (deps.empty() ? std::string("nothing") : deps));
        if (!by.empty()) add_child(box, "Label", "packages-dependents", "jage-dim", "required by " + by);
        show_parts(s, box, p, folder, source, cmake_module);
        ui::Element& bar = add_child(box, "VisualElement", "", "jage-toolbar");
        const Value* direct = p.find("direct");
        const bool row = direct != nullptr && direct->as_bool();
        // the versions the feeds offer, read off the UI thread once the feeds were checked
        std::vector<std::string> versions;
        if (source == "feed" && feeds_checked_) {
            const auto got = reads_->versions.find(name);
            if (got == reads_->versions.end()) {
                read_feeds(s, kInfoJob, "Reading the versions of " + name, page_args(s, {"info", name}), false, name);
                add_child(box, "Label", "packages-versions-reading", "jage-hint", "Reading the versions the feeds offer");
            } else {
                for (const Value& v : package_array(got->second, "versions")) {
                    const Value* c = v.find("candidate");
                    if (c != nullptr && c->as_bool()) versions.push_back(package_text(v, "version"));
                }
                if (const Value* e = got->second.find("error")) add_child(box, "Label", "packages-versions-error", "jage-console--error", e->as_string());
            }
        }
        const std::string chosen = chosen_.first == name ? chosen_.second : std::string();
        if (row && !versions.empty()) {
            // the locked version stays a choice when the feeds no longer offer it as a candidate
            if (std::find(versions.begin(), versions.end(), locked) == versions.end()) versions.insert(versions.begin(), locked);
            ui::Element& menu = add_child(bar, "Dropdown", "packages-version", "");
            std::string choices;
            for (const std::string& v : versions) ui::append_choice(choices, v);
            menu.set_attribute("choices", choices);
            const auto current = std::find(versions.begin(), versions.end(), chosen.empty() ? locked : chosen);
            if (current != versions.end()) menu.set_selected_index(static_cast<std::size_t>(current - versions.begin()));
            menu.on_change = [this, versions, name](ui::Element& e) { chosen_ = {name, versions[std::min<std::size_t>(e.selected_index(), versions.size() - 1)]}; dirty = true; };
        }
        if (source == "feed" || source == "git") {
            ui::Element& update = add_child(bar, "Button", "packages-update", "", "Update");
            const std::string to = row && source == "feed" && !chosen.empty() && chosen != locked ? chosen : std::string();
            update.on_click = [&s, this, name, to](ui::Element&) {
                Object o{{"names", Value(Array{Value(name)})}};
                if (!to.empty()) o.emplace_back("to", Value(to));
                chosen_ = {};
                act(s, "package.update", with_feeds(std::move(o)));
            };
        }
        if (row) {
            ui::Element& remove = add_child(bar, "Button", "packages-remove", "", "Remove");
            remove.on_click = [&s, this, name](ui::Element&) {
                act(s, "package.remove", Value(Object{{"name", Value(name)}}));
                if (action_error_.empty()) selected_.clear();  // a refused remove keeps the row selected
            };
        }
        if (source == "feed" || source == "git") {
            ui::Element& verify = add_child(bar, "Button", "packages-verify", "", "Verify");
            verify.on_click = [&s, this, name](ui::Element&) {
                const CommandResult r = s.run("package.verify", Value(Object{{"name", Value(name)}}));
                action_error_ = r.ok ? std::string() : r.error;
                verified_.clear();
                if (r.ok)
                    for (const Value& x : package_array(r.value, "packages")) {
                        const auto& m = package_array(x, "mismatches");
                        verified_ += package_text(x, "name") + " " + package_text(x, "signing") + ": " + (m.empty() ? std::string("matches what it was signed as") : std::to_string(m.size()) + " files differ, the first " + m.front().as_string());
                    }
                dirty = true;
            };
        }
        if (package_state == "linked") {
            ui::Element& unlink = add_child(bar, "Button", "packages-unlink", "", "Unlink");
            unlink.on_click = [&s, this, name](ui::Element&) { act(s, "package.unlink", Value(Object{{"name", Value(name)}})); };
        }
        if (!verified_.empty()) add_child(box, "Label", "packages-verified", "jage-dim", verified_);
    }

    // the build steps, the parts with the count and size of the assets and the native keys, read once per package and list
    struct Parts { build::PackageParts parts; std::vector<std::string> steps; bool read = false; };
    void show_parts(Session& s, ui::Element& box, const Value& p, const std::string& folder, const std::string& source, const std::string& cmake_module) {
        const std::string name = package_text(p, "name");
        const Parts* const read = parts_read_.now(s, name + " " + source + " " + folder, std::to_string(list_key_.first) + " " + std::to_string(list_key_.second), [folder, source] {
            Parts p;
            std::string why;
            if (!folder.empty()) {
                assets::PackageDescriptor descriptor;
                const auto how = source == "feed" ? assets::DescriptorRead::StoreEntry : assets::DescriptorRead::Source;
                if (assets::read_package_descriptor(folder, descriptor, why, how) && descriptor.build_steps.type() == core::json::Type::Array)
                    for (const Value& step : descriptor.build_steps.as_array()) p.steps.push_back(core::json::write_line(step));
            }
            p.read = !folder.empty() && platform::is_directory(folder) && package_parts(folder, source, p.parts, why);
            return p;
        }, [this] { dirty = true; });
        for (std::size_t i = 0; read != nullptr && i < read->steps.size(); ++i)
            add_child(box, "Label", "packages-build-step-" + std::to_string(i), "jage-dim", "build_steps " + read->steps[i]);
        if (read == nullptr || !read->read) {
            std::string listed;
            for (const Value& x : package_array(p, "parts")) listed += (listed.empty() ? "" : ", ") + x.as_string();
            add_child(box, "Label", "packages-parts", "jage-dim", "parts " + (listed.empty() ? std::string("none") : listed));
            return;
        }
        const build::PackageParts& parts = read->parts;
        add_child(box, "Label", "packages-parts", "jage-dim", "parts " + (parts.content.empty() ? std::string("none") : joined(parts.content)));
        add_child(box, "Label", "packages-assets", "jage-dim", "assets " + std::to_string(parts.assets) + (parts.assets == 1 ? " file, " : " files, ") + size_text(parts.asset_bytes));
        if (!parts.native.empty()) add_child(box, "Label", "packages-native", "jage-dim", "native keys " + joined(parts.native));
        if (!cmake_module.empty()) add_child(box, "Label", "packages-cmake", "jage-dim", "CMake module " + cmake_module);
    }

    // what the configured feeds offer, read on Check feeds only and off the UI thread: the first view reads no network
    void show_available(Session& s, ui::Element& root) {
        if (!feeds_checked_) return;
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "", "jage-title", "Available");
        ui::Element& field = add_child(bar, "TextField", "packages-search", "jage-grow", query_);
        field.set_attribute("placeholder", "search name and description");
        field.on_confirm = [this](ui::Element& f) { query_ = f.text(); ++reads_->search_generation; reads_->search = Value(); dirty = true; };
        if (reads_->search.is_null()) {
            std::vector<std::string> args{"search"};
            if (!query_.empty()) args.push_back(query_);
            read_feeds(s, kSearchJob, "Reading the package feeds", page_args(s, std::move(args)), true);
            add_child(root, "Label", "packages-reading", "jage-hint", "Reading the feeds");
            return;
        }
        const Value& search = reads_->search;
        if (const Value* e = search.find("error")) { add_child(root, "Label", "packages-search-error", "jage-console--error", e->as_string()); return; }
        if (package_array(search, "feeds").empty()) add_child(root, "Label", "packages-no-feed", "jage-hint", "no feed is configured: jage export feeds add <name> <folder or URL>");
        ui::Element& list = add_child(root, "VisualElement", "packages-available", "");
        const auto& in_project = package_array(list_, "packages");
        for (const Value& p : package_array(search, "packages")) {
            const std::string name = package_text(p, "name"), package_state = package_text(p, "state");
            const bool held = std::any_of(in_project.begin(), in_project.end(), [&](const Value& x) { return package_text(x, "name") == name; });
            ui::Element& row = add_child(list, "VisualElement", "packages-available-" + name, "jage-row");
            const std::string shown = package_text(p, "display_name").empty() ? name : package_text(p, "display_name") + " (" + name + ")";
            add_child(row, "Label", "", "jage-row__name jage-grow", shown + (package_text(p, "candidate").empty() ? std::string() : " " + package_text(p, "candidate")));
            add_child(row, "Label", "packages-available-state-" + name, package_state == "needs-licence" ? "jage-console--warning" : "jage-dim",
                      (held ? std::string("in project") : package_state) + ", " + package_text(p, "class") + ", " + package_text(p, "feed"));
            if (!package_text(p, "description").empty()) add_child(row, "Label", "", "jage-meta", package_text(p, "description"));
            if (!held && package_state != "needs-licence" && !package_text(p, "candidate").empty()) {
                ui::Element& add = add_child(row, "Button", "packages-add-" + name, "", "Add");
                add.on_click = [&s, this, name](ui::Element&) { act(s, "package.add", with_feeds({{"package", Value(name)}})); };
            }
        }
        // a vendor class whose key this user lacks: the key-file field of the Build panel, kept for the reads and installs after
        for (const Value& c : package_array(search, "needs_key")) {
            const std::string access = c.as_string();
            ui::Element& row = add_child(list, "VisualElement", "packages-needs-key-" + access, "jage-row");
            add_child(row, "Label", "", "jage-grow jage-console--warning", "needs-key " + access);
            ui::Element& key = add_child(row, "TextField", "packages-key-" + access, "jage-grow", "");
            key.set_attribute("placeholder", "key file of " + access);
            ui::Element& use = add_child(row, "Button", "packages-use-key-" + access, "", "Use key");
            use.on_click = [this, &key, access](ui::Element&) {
                // the key file reads as the CLI reads it and is the key of this row's class; it takes that class's place
                const std::string file = key.text();
                build::ExportKey read;
                std::string why;
                if (file.empty()) action_error_ = "key file of " + access + ": give the file's path";
                else if (!build::read_export_key_file(file, read, why)) action_error_ = "key file " + file + ": " + why;
                else if (read.access != access) action_error_ = "key file " + file + " holds the key of " + read.access + ", not of " + access;
                else {
                    action_error_.clear();
                    std::erase_if(key_files_, [&](const std::string& f) { build::ExportKey k; std::string e; return build::read_export_key_file(f, k, e) && k.access == access; });
                    key_files_.push_back(file);
                    forget_reads();
                }
                dirty = true;
            };
        }
        std::size_t i = 0;
        for (const Value& n : package_array(search, "notes")) add_child(root, "Label", "packages-search-note-" + std::to_string(i++), "jage-dim", n.as_string());
    }

    Value list_;
    std::shared_ptr<FeedReads> reads_ = std::make_shared<FeedReads>();
    std::pair<std::uint64_t, std::uint64_t> list_key_{};
    std::uint64_t project_key_ = 0;
    bool feeds_checked_ = false;
    std::string selected_, query_, action_error_, verified_;
    std::pair<std::string, std::string> chosen_;  // the version picked in the menu and the package it was picked for
    HeldRead<Parts> parts_read_;
    std::vector<std::string> key_files_;
};

}  // namespace

std::unique_ptr<Panel> make_packages_panel() { return std::make_unique<PackagesPanel>(); }

void link_package_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("package.list", "List Packages", "Packages", "", "the project's packages with source, class, signing and state, and the lock's state (jage package list --json)", {}, &package_list, true, false, false, None);
JAGE_EDITOR_COMMAND("package.search", "Search Package Feeds", "Packages", "", "what the configured feeds offer this engine: candidate, newest, class and state per package (jage package search --json)", kSearch, &package_search, false, false, false, None);
JAGE_EDITOR_COMMAND("package.info", "Package Info", "Packages", "", "a package by name from the store or the feeds, an archive or a folder: descriptor, parts and versions with their engine ranges (jage package info --json)", kInfo, &package_info, false, false, false, None);
JAGE_EDITOR_COMMAND("package.outdated", "Outdated Packages", "Packages", "", "per package the locked version, the newest candidate and why a newer one is none (jage package outdated --json)", kOutdated, &package_outdated, true, false, false, None);
JAGE_EDITOR_COMMAND("package.verify", "Verify Packages", "Packages", "", "the store entries of the lock against what they were signed as, or an archive or a package folder as an install or pack reads it (jage package verify --json)", kVerify, &package_verify, true, false, false, None);
JAGE_EDITOR_COMMAND("package.add", "Add Package", "Packages", "", "adds a dependency from a feed, a folder or a git source, resolves and installs it, as an operation of the group package (jage package add --progress)", kAdd, &package_add, true, false, false, None);
JAGE_EDITOR_COMMAND("package.update", "Update Packages", "Packages", "", "takes newer versions of feed and git packages and installs them, as an operation of the group package (jage package update --progress)", kUpdate, &package_update, true, false, false, None);
JAGE_EDITOR_COMMAND("package.resolve", "Resolve Packages", "Packages", "", "writes the lock from the dependencies and installs what it names, as an operation of the group package (jage package resolve --progress)", kResolve, &package_resolve, true, false, false, None);
JAGE_EDITOR_COMMAND("package.restore", "Restore Packages", "Packages", "", "installs exactly the lock into the store, as an operation of the group package (jage package restore --progress)", kRestore, &package_restore, true, false, false, None);
JAGE_EDITOR_COMMAND("package.remove", "Remove Package", "Packages", "", "removes a dependency, resolves and installs the new lock, as an operation of the group package (jage package remove --progress); refused while another package needs it; dry_run runs jage package remove --dry-run --json", kRemove, &package_remove, true, false, false, None);
JAGE_EDITOR_COMMAND("package.link", "Link Package", "Packages", "", "takes a locked package from a folder on this machine in place of the lock's (jage package link --json)", kLink, &package_link, true, false, false, None);
JAGE_EDITOR_COMMAND("package.unlink", "Unlink Package", "Packages", "", "takes a linked package from the lock again (jage package unlink --json)", kUnlink, &package_unlink, true, false, false, None);
