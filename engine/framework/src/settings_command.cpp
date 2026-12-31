#include "jage/framework/standard_settings.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/sim/run.hpp"
#include "jage/core/probes.hpp"
#include "jage/debug/targets.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::framework {
namespace {
using namespace jage::core::json;
Settings* (*active)() = nullptr;
constexpr int kBusyWaitMs = 60000;  // an editor answers between frames, and the first ones of a play start can take seconds

int refuse(std::string_view reason) {
    jage::core::command_result("settings: " + std::string(reason) + "\n");
    return 1;
}

int remote(std::string_view target, std::string_view args) {
    jage::debug::Discovery d;
    jage::debug::Attached peer;
    std::string error;
    if (!jage::debug::resolve_target(target, jage::debug::discovery_directory(), d, error)) return refuse(error);
    if (!jage::debug::attach_to(d, peer, error)) {
        if (!peer.unanswered) return refuse(error);
        jage::core::emit(jage::core::Severity::Warning, "settings", "the session is starting or busy with a frame; waiting up to " + std::to_string(kBusyWaitMs / 1000) + " s for it");
        peer = {};
        if (!jage::debug::attach_to(d, peer, error, kBusyWaitMs)) return refuse(error);
    }
    Value request(Object{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                         {"params", Object{{"name", "cli.settings"}, {"arguments", Object{{"args", args}}}}}});
    peer.stream.set_timeout(kBusyWaitMs);
    if (!peer.stream.send_all(write_line(request) + "\n")) return refuse("cannot send settings command");
    auto& line = peer.rest;
    std::uint8_t bytes[4096];
    while (line.size() < 4 * 1024 * 1024) {
        const auto end = line.find('\n');
        if (end == line.npos) {
            const auto count = peer.stream.recv_some(bytes);
            if (count <= 0) break;
            line.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(count));
            continue;
        }
        Value message;
        ParseError problem;
        if (!parse(std::string_view(line).substr(0, end), message, problem)) break;
        line.erase(0, end + 1);
        const auto* id = message.find("id");
        if (!id || id->as_int() != 1) continue;
        const auto* result = message.find("result");
        const auto* body = result ? result->find("content") : nullptr;
        if (!body || body->type() != Type::Array || body->as_array().empty()) break;
        const auto* text = body->as_array().front().find("text");
        Value response;
        if (!text || !parse(text->as_string(), response, problem)) return refuse("the editor must be started with --attach");
        const auto* output = response.find("output");
        const auto* code = response.find("exit_code");
        if (!output || !code) break;
        jage::core::command_result(output->as_string());
        return code->as_int() == 0 ? 0 : 1;
    }
    return refuse("no settings reply from session");
}

int settings_command(std::span<const std::string_view> args) {
    if (args.empty()) return 2;
    const auto op = args.front();
    const bool list = op == "list";
    const bool answer = op == "keep" || op == "revert";
    if (!list && !answer && op != "get" && op != "set" && op != "reset") return 2;
    const std::size_t count = list || answer ? 1 : op == "set" ? 3 : 2;
    if (args.size() < count) return 2;
    const auto key = list || answer ? std::string_view{} : args[1];
    bool json = false, session = false;
    std::string project, profile, target;
    for (std::size_t i = count; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--session") {
            session = true;
            if (i + 1 < args.size() && !args[i + 1].starts_with("--")) target = args[++i];
        } else if (i + 1 == args.size()) return 2;
        else if (args[i] == "--project") project = args[++i];
        else if (args[i] == "--profile") profile = args[++i];
        else return 2;
    }
    auto execute = [&](Settings& registry) {
        std::string error;
        if (answer) {
            if (!registry.display_seconds()) return refuse("no display change to confirm");
            if (op == "keep" && !registry.keep_display()) return refuse("cannot save display choices");
            if (op == "revert") registry.revert();
            jage::core::command_result(json ? "{\"confirmed\":" + std::string(op == "keep" ? "true" : "false") + "}\n" : std::string(op) + "\n");
            return 0;
        }
        if (!list && !registry.find(key)) return refuse("unknown setting " + std::string(key));
        if (op == "set" || op == "reset") {
            const bool ok = op == "reset" ? registry.reset_value(key, error) : registry.set(key, args[2], error);
            if (!ok) return refuse(error);
            if (!registry.apply(key)) return refuse("cannot save preferences");
        }
        Array result;
        std::string text;
        for (const auto* row : registry.rows(true)) {
            if (!list && row->desc.key != key) continue;
            auto item = describe(*row);
            if (registry.display_seconds()) item.set("display_seconds", registry.display_seconds());
            if (json) result.push_back(std::move(item));
            else text += row->desc.key + "\t" + item.find("type")->as_string() + "\t" + setting_text(row->desc, row->value) +
                         "\tdefault=" + setting_text(row->desc, row->desc.initial) + (row->visible ? "\tvisible\n" : "\thidden\n");
        }
        if (json) text = list ? write(Value(std::move(result))) : write(result.front());
        jage::core::command_result(text);
        return 0;
    };
    if (session) {
        if (!profile.empty() || !project.empty()) return 2;
        if (target.empty()) {
            auto* live = active ? active() : nullptr;
            if (!live) return refuse("no running game in this session");
            const jage::platform::CallMarksScope as_player(jage::platform::CallMarks::current().of_play());  // the running game saves its own choice
            return execute(*live);
        }
        std::string request;
        for (auto part : args.first(count)) {
            if (part.find_first_of("\"\r\n") != part.npos) return 2;
            request += "\"" + std::string(part) + "\" ";
        }
        return remote(target, request + (json ? "--json --session" : "--session"));
    }
    if (answer) return refuse("display confirmation requires a session");
    const jage::platform::ResolvedRoot root(project.empty() ? "." : project);
    std::string path, error, text;
    std::string product;
    if (!settings_product(project.empty() ? "." : project, product, error)) return refuse(error);
    if (!root.inside("assets/" + std::string(settings_path), path, error)) return refuse(error);
    if (jage::platform::exists(path) && (!jage::platform::read_text(path, text) || text.empty())) return refuse("cannot read settings.json");
    if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
    if (op == "set" || op == "reset") jage::platform::mark_new_game_folder(product);
    Settings registry(profile.empty() ? settings_profile() : profile, product);
    StandardOptions options;
    options.offline = true;
    options.project = project.empty() ? "." : project;
    options.product = product;
    StandardSettings standard(std::move(options));
    return registry.install(text, error, &standard) ? execute(registry) : refuse(error);
}

bool settings_probe() {
    Settings s;
    SettingDesc d;
    d.key = "game.hints";
    d.apply = Apply::OnConfirm;
    std::string error;
    if (!s.add(d, "probe", error) || !s.set(d.key, "true", error) || !s.pending()) return false;
    s.revert();
    return !s.pending() && !std::get<bool>(*s.get(d.key));
}
}  // namespace

void set_settings_session(Settings* (*current)()) {
    active = current;
    jage::sim::set_run_settings_source({
        []() -> const SettingTexts* {
            auto* s = active ? active() : nullptr;
            return s ? &s->simulation_values() : nullptr;
        },
        [](const SettingTexts* values) {
            if (auto* s = active ? active() : nullptr) s->restore_simulation(values);
        }});
}
}  // namespace jage::framework

JAGE_COMMAND("settings", "framework", "inspect and edit a game's typed settings",
             "list | get <key> | set <key> <value> | reset <key> | keep | revert [--project <folder> | --session [target]] [--profile p] [--json]",
             &jage::framework::settings_command, None,
             {.values = "profile", .paths = "project session", .flags = "json"});
JAGE_TEST_SCENE_PROBE("settings", "framework", &jage::framework::settings_probe);
