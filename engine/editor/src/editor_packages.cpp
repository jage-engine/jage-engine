// source: own, manual 14 "Editor packages"
#include "editor_code.hpp"
#include "jage/core/mcp_caller.hpp"
#include <algorithm>

namespace jage::editor {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value EditorCode::requirements() const {
    Array result;
    for (const auto& r : installed.required)
        result.emplace_back(Object{{"name", Value(r.name)}, {"version", Value(r.version)}, {"below", Value(r.below)}, {"purpose", Value(r.purpose)},
                                   {"installed", Value(r.installed)}, {"problem", Value(r.problem)}, {"install", Value(r.install())}});
    return Value(std::move(result));
}

namespace {
CommandResult required(Session& s, const CommandArgs&) {
    const auto& tools = editor_code(s);
    return CommandResult::success(Value(Object{{"required", tools.requirements()}, {"missing", Value(tools.installed.missing())}}));
}

struct Change {
    build::EditorPackageChange request;
    std::string action, error, file, message, signing, question;
    Value result;
    build::EditorPackages checked;
    Value settings;
    std::uint64_t project = 0;

    void run() {
        if (action == "extension.keygen") {
            build::EditorAuthor author;
            if (build::make_editor_key(request.name, author, error))
                result = Value(Object{{"author", Value(author.name)}, {"public_key", Value(author.key)}, {"fingerprint", Value(author.fingerprint)}});
            return;
        }
        if (action == "extension.keys") {
            std::vector<build::EditorAuthor> authors;
            if (!build::editor_authors(authors, error)) return;
            Array keys;
            for (const auto& a : authors)
                keys.emplace_back(Object{{"author", Value(a.name)}, {"public_key", Value(a.key)}, {"fingerprint", Value(a.fingerprint)}});
            result = Value(Object{{"authors", Value(std::move(keys))}});
            return;
        }
        if (action == "extension.forget") {
            if (build::forget_editor_author(request.key, error)) result = Value(Object{{"removed", Value(request.key)}});
            return;
        }
        if (action == "extension.pack") {
            if (build::pack_editor_package(request, file, error)) message = "Wrote " + file;
            return;
        }
        if (action == "extension.remove") {
            if (!build::remove_editor_package(request.name, error)) return;
            message = "Removed " + request.name;
        } else {
            if (!build::install_editor_package(request, signing, error)) return;
            message = "Installed " + request.name + " " + request.version + ". ";
            if (signing == "development") message += "Signed with the development key. ";
            message += "Reopen the project to use it.";
        }
        checked = build::editor_packages(settings, false);
    }

    CommandResult finish(Session& s) {
        if (!result.is_null()) {
            message = core::json::write(result);
            return CommandResult::success(std::move(result));
        }
        if (message.empty()) return CommandResult::fail(error.empty() ? action + " failed for " + request.name : error);
        auto& code = editor_code(s);
        if (action != "extension.pack" && project == s.project_revision()) {
            if (action == "extension.remove") code.stop_packages(s, request.name);
            std::erase_if(code.installed.packages, [&](const auto& p) { return p.name == request.name; });
            if (action == "extension.install") {
                auto& installed = code.installed.packages.emplace_back();
                installed.name = request.name;
                installed.version = request.version;
                installed.signing = signing;
            }
            code.installed.required = std::move(checked.required);
            code.installed.error = std::move(checked.error);
            s.touch("packages");
        }
        return CommandResult::success(Value(Object{{"name", Value(request.name)}, {"version", Value(request.version)},
                                                  {"message", Value(message)}, {"signing", Value(signing)}, {"file", Value(file)}, {"units", *code.list(s).find("units")}}));
    }
};

CommandResult change_package(Session& s, std::string_view action, build::EditorPackageChange request) {
    const bool person = !core::mcp_call() && !s.asks_nobody() && !s.replaying();
    if (!person && (action == "extension.keygen" || action == "extension.forget" || !request.key.empty()))
        return CommandResult::fail("Manage editor author keys and sign your tools in a terminal.");
    auto task = std::make_shared<Change>();
    task->action = action;
    task->project = s.project_revision();
    if (s.has_project()) task->settings = s.project()->settings();
    task->request = std::move(request);
    if (action == "extension.install" && person && s.ask_editor_author && !task->request.confirm) {
        if (s.in_window()) {
            task->request.confirm = [job = task.get()](const std::string& identity) { job->question = identity; return false; };
        } else task->request.confirm = s.ask_editor_author;
    }
    const auto& c = task->request;
    if (!s.in_window()) {
        task->run();
        return task->finish(s);
    }
    std::string error;
    if (!s.start_background("editor-package", task->action + " " + c.name, [task] { task->run(); }, [task](Session& session) {
            if (!task->question.empty() && session.project_revision() == task->project && session.ask_editor_author &&
                session.ask_editor_author(task->question)) {
                task->request.confirm = [approved = task->question](const std::string& identity) { return identity == approved; };
                const auto retry = change_package(session, task->action, std::move(task->request));
                if (retry.ok) return;
                task->error = retry.error;
            }
            const auto answer = task->finish(session);
            const auto& notice = answer.ok ? task->message : answer.error;
            session.log(answer.ok ? core::Severity::Info : core::Severity::Error, "extension", notice);
            if (session.project_revision() == task->project) {
                editor_code(session).package_notice = notice;
                session.touch("packages");
            }
        }, error, Session::JobPanels::Leave)) return CommandResult::fail(error);
    return CommandResult::success(Value(Object{{"started", Value(true)}, {"name", Value(c.name)}}));
}

CommandResult pack(Session& s, const CommandArgs& a) {
    build::EditorPackageChange c;
    c.name = a.str("name");
    c.version = a.str("version");
    c.access = a.str("class");
    c.key = a.str("key");
    const auto out = a.str("out"), feed = a.str("feed");
    std::string error;
    if (!caller_path(s, "assembly", a.str("assembly"), Reach::Read, c.assembly, error) ||
        (!out.empty() && !caller_path(s, "out", out, Reach::Write, c.archive, error)) ||
        (!feed.empty() && !caller_path(s, "feed", feed, Reach::Write, c.feed, error))) return CommandResult::fail(error);
    return change_package(s, a.command, std::move(c));
}

CommandResult install(Session& s, const CommandArgs& a) {
    build::EditorPackageChange c;
    c.name = a.str("name");
    c.version = a.str("version");
    c.feed = a.str("feed");
    const auto archive = a.str("archive");
    std::string error;
    if (!archive.empty() && !caller_path(s, "archive", archive, Reach::Read, c.archive, error)) return CommandResult::fail(error);
    return change_package(s, a.command, std::move(c));
}

CommandResult remove_package(Session& s, const CommandArgs& a) {
    if (s.playing() || s.play_starting()) return CommandResult::fail("Stop Play before changing editor extensions.");
    build::EditorPackageChange c;
    c.name = a.str("name");
    return change_package(s, a.command, std::move(c));
}

CommandResult keygen(Session& s, const CommandArgs& a) {
    build::EditorPackageChange c;
    c.name = a.str("author");
    return change_package(s, a.command, std::move(c));
}

CommandResult keys(Session& s, const CommandArgs& a) { return change_package(s, a.command, {}); }

CommandResult forget(Session& s, const CommandArgs& a) {
    build::EditorPackageChange c;
    c.key = a.str("fingerprint");
    return change_package(s, a.command, std::move(c));
}

constexpr CommandParam kAuthor[] = {{"author", "string", "name shown at installation", true}};
constexpr CommandParam kForget[] = {{"fingerprint", "string", "SHA-256 fingerprint from extension.keys", true}};
constexpr CommandParam kPack[] = {
    {"key", "string", "author fingerprint from extension.keygen", false},
    {"name", "string", "lower-case editor package name", true}, {"version", "string", "exact package version", true},
    {"assembly", "string", "managed editor assembly", true}, {"feed", "string", "destination feed folder", false},
    {"out", "string", "single archive instead of a feed", false}, {"class", "string", "export signing class, default public", false}
};
constexpr CommandParam kInstall[] = {
    {"name", "string", "editor package name", true}, {"version", "string", "exact package version", true},
    {"feed", "string", "configured feed name", false}, {"archive", "string", "archive file instead of a feed", false}
};
constexpr CommandParam kRemove[] = {{"name", "string", "installed editor package", true}};
constexpr std::span<const CommandParam> kNone{};
}  // namespace

JAGE_EDITOR_COMMAND("extension.keygen", "Create Editor Key", "Packages", "", "make a private signing key and show its public key and fingerprint", kAuthor, &keygen, false, false, false, None);
JAGE_EDITOR_COMMAND("extension.keys", "Editor Authors", "Packages", "", "list accepted editor author keys", kNone, &keys, false, false, false, None);
JAGE_EDITOR_COMMAND("extension.forget", "Forget Editor Author", "Packages", "", "remove an accepted author key for future opens", kForget, &forget, false, false, false, None);
JAGE_EDITOR_COMMAND("extension.pack", "Pack Editor Tools", "Packages", "", "sign an editor assembly for this engine and write an archive or a feed", kPack, &pack, false, false, false, None);
JAGE_EDITOR_COMMAND("extension.install", "Install Editor Tools", "Packages", "", "install a signed package for this user, effective on the next trusted open", kInstall, &install, false, false, false, None);
JAGE_EDITOR_COMMAND("extension.remove", "Remove Editor Tools", "Packages", "", "stop an editor package and remove it for this user", kRemove, &remove_package, false, false, false, Runs);
JAGE_EDITOR_COMMAND("extension.required", "Required Editor Tools", "Packages", "", "list required editor packages with versions, purpose and install commands", kNone, &required, true, false, false, None);
}  // namespace jage::editor
