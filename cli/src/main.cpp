#ifdef JAGE_SCRIPTED_PROVIDER
#include "test_provider.hpp"
#endif
#ifdef JAGE_CLI_ENGINE_PARTS
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/shared_shaders.hpp"
#endif
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef JAGE_DEVELOPER_CLI
#include "jage/shaders/compiler.hpp"
#endif
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/entry.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/agreed_terms.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#ifndef JAGE_PROFILE_server
#include "jage/player/player.hpp"
#endif
#include "jage/scripting/host.hpp"

namespace {

void cli_sink(const jage::core::Diagnostic& d, void*) {
    // an audit line is kept at Info: an operator's erase leaves its trace on the console of a server
    // and so are a download of an engine part, which names its size before it starts, and a run that waits for a debugger
    if (d.severity < jage::core::Severity::Warning && !((d.subsystem == "audit" || d.subsystem == "engine-part" || d.subsystem == "debugger") && d.severity == jage::core::Severity::Info)) return;
    std::fprintf(stderr, "%.*s: %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(),
                 static_cast<int>(d.message.size()), d.message.data());
}

// the folder a command works in: --project, a named folder with a project.json, else the one it runs in
std::string project_of(const std::vector<std::string_view>& args) {
    const auto holds_project = [](std::string_view folder) { return jage::platform::exists(jage::platform::join(folder, "project.json")); };
    for (std::size_t i = 0; i + 1 < args.size() && args[i] != "--"; ++i)
        if (args[i] == "--project") return jage::platform::normalize_as_used(args[i + 1]);
    for (const std::string_view a : args) {
        if (a == "--") break;
        if (!a.empty() && !a.starts_with("-") && holds_project(a)) return jage::platform::normalize_as_used(a);
    }
    std::string here = jage::platform::current_directory();
    return holds_project(here) ? here : std::string();
}

// A crash of any command leaves a report on this machine (manual 04, "Crash reports"); the sanitizers report on their own.
void report_crashes(std::string_view command, const std::vector<std::string_view>& args) {
    if (!jage::core::build_sanitizer().empty() || !jage::platform::crash_report_available()) return;
    if (!jage::platform::install_crash_report(jage::platform::engine_crash_start(jage::platform::CrashRole::Command, command))) return;
    jage::platform::set_crash_project(project_of(args));
}

// The terms of Microsoft's files, once and on stderr (manual 28, "Files by Microsoft"): the editor asks on its own, and the server an MCP call came through said them.
void say_terms_before(std::string_view command) {
    if (command != "editor" && command != "licences" && !jage::core::mcp_call()) jage::platform::say_terms();
}

int dispatch(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
        say_terms_before("help");
        return jage::core::find_command("help")->fn({});
    }
    const std::string_view word = argv[1];
    const jage::core::Command* c = jage::core::find_command(word == "--version" ? "version" : word);
    if (c == nullptr) {
        jage::core::emit(jage::core::Severity::Error, "cli", "unknown command");
        jage::core::find_command("help")->fn({});
        return 2;
    }
    std::vector<std::string_view> given(argv + 2, argv + argc);
    report_crashes(c->name, given);
    // a jage an MCP call started (JAGE_CONFINE) takes paths inside its folders, its read folders and the temp folder only, and opens no session of its own
    bool confined = false;
    if (std::string error; !jage::platform::adopt_confinement(confined, error)) {
        jage::core::emit(jage::core::Severity::Error, "cli", error);
        return 2;
    }
    if (confined) {
        const std::string_view name = c->name;
        const jage::platform::Confinement& held = *jage::platform::confinement();
        std::vector<std::string> folders = held.folders;
        folders.insert(folders.end(), held.read.begin(), held.read.end());
        folders.push_back(jage::platform::normalize_as_used(jage::platform::temp_directory()));
        const bool own_session = name == "edit" || name == "editor" || name == "mcp" || (name == "editor-restart" && !(given.size() == 1 && given[0] == "--check")) || jage::core::starts_another_engine(name, given);
        std::string why = own_session ? std::string("it opens an editor session or server of its own")
                                      : jage::platform::confined_argument_refusal(given, folders, {}, c);
        if (!why.empty()) {
            jage::core::emit(jage::core::Severity::Error, "cli", "jage " + std::string(name) + " started for an MCP call (JAGE_CONFINE) is refused: " + why);
            return 2;
        }
    }
    if (!confined) say_terms_before(c->name);
    if (std::size_t at = 0; jage::core::starts_another_engine(c->name, given, &at)) {
        for (std::size_t i = 0; i < at; ++i)
            if (given[i] == "--batch-mode") jage::platform::set_batch_mode(true);
        return jage::core::run_command(*c, std::span(given).subspan(at));
    }
    std::vector<std::string_view> args;
    bool game_arguments = false;  // --jobs only before a "--", --batch-mode anywhere
    for (std::size_t i = 0; i < given.size(); ++i) {
        if (given[i] == "--") game_arguments = true;
        if (given[i] == "--batch-mode") jage::platform::set_batch_mode(true);  // no windows or dialogs, whichever command runs
        else if (game_arguments || !jage::jobs::take_jobs_option(given, i)) args.push_back(given[i]);
    }
#ifndef JAGE_PROFILE_server
    if (c->name == "play") jage::player::set_play_ends_process();
#endif
    return jage::core::run_command(*c, args);
}

}  // namespace

void prepare_process_clr_env(int argc, char** argv) {
    std::string_view gc_arg;
    bool has_debug = false;
    for (int i = 2; i < argc; ++i) {
        const std::string_view a(argv[i]);
        if (a == "--") break;
        if (a == "--debug") has_debug = true;
        else if (a == "--gc" && i + 1 < argc) gc_arg = argv[++i];
        else if (a.starts_with("--gc=")) gc_arg = a.substr(5);
    }
    const jage::scripting::GcProfile* gc = gc_arg.empty() ? &jage::scripting::default_gc_profile() : jage::scripting::find_gc_profile(gc_arg);
    if (gc != nullptr) (void)jage::scripting::apply_gc_environment(*gc, false);
    if (!has_debug && !jage::scripting::clr_diagnostics_default(jage::core::profile_name())) {
        std::string ignored;
        (void)jage::scripting::prepare_clr_diagnostics(ignored);
    }
}

int main(int argc, char** argv) {
    const jage::platform::EntryArguments entry_arguments(argc, argv);
#ifdef JAGE_DEVELOPER_CLI
    jage::core::set_installed_engine(false);  // no install takes this program, with a release key compiled in or without
    if (argc > 1 && std::string_view(argv[1]) == "play-built") {
        jage::shaders::withhold_compiler();  // the build ships no shader source: its pack answers, as for its own player
        return jage::player::main_entry(argc - 1, argv + 1);
    }
    jage::core::set_program_name("jage-dev");
#endif
    jage::platform::quiet_system_error_boxes(jage::platform::CrashReports::Keep);
    jage::core::set_diagnostic_sink(&cli_sink, nullptr);
    // a test that ends this process at its limit shows what was printed so far (manual 01, "Test limits")
    if (std::string limit; jage::platform::get_env("JAGE_TEST_LIMIT_S", limit)) std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef JAGE_SCRIPTED_PROVIDER
    std::string script;
    if (jage::platform::get_env("JAGE_ANTICHEAT_TEST", script) && script == "1") {
        static jage::replication::ScriptedProvider provider;
        if (jage::platform::get_env("JAGE_ANTICHEAT_STATE", script)) {
            using jage::replication::Integrity;
            if (script == "silent") provider.script = Integrity::Unknown;
            else if (script == "violated") provider.script = Integrity::Violated;
            else if (script == "unprotected") provider.script = Integrity::Unprotected;
        }
        (void)jage::replication::register_provider(provider);
    }
#endif
#ifdef JAGE_TERMS_STAND_IN
    if (std::string texts; jage::platform::get_env("JAGE_TEST_TERMS", texts) && !texts.empty()) jage::platform::set_terms_folder(jage::platform::normalize_as_used(texts));
#endif
#if defined(__APPLE__) || defined(__linux__)
    jage::platform::end_with_starter();
#endif
    prepare_process_clr_env(argc, argv);
#ifdef JAGE_CLI_ENGINE_PARTS
    jage::core::set_engine_part_provider({&jage::build::engine_lacks, &jage::build::fetch_for_command, &jage::build::part_repair});
    jage::build::share_compiled_shaders();
#endif
    const int code = dispatch(argc, argv);
    std::fflush(stdout);  // the C runtime's flush when a Windows process ends is lost now and then
    return code;
}
