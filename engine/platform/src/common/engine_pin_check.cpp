#include "jage/platform/engine_pin.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

bool read_pin_env_ignore() {
    std::string val;
    return get_env("JAGE_ENGINE_PIN", val) && val == "ignore";
}

// the version an installed engine's share/jage/engine.json names, empty without one
bool installed_version(const std::string& folder, std::string& version) {
    std::string text;
    version.clear();
    if (!read_text(join(folder, "share/jage/engine.json"), text)) return false;
    core::json::Value v;
    core::json::ParseError perr;
    if (core::json::parse(text, v, perr))
        if (const auto* x = v.find("version"); x != nullptr && x->type() == core::json::Type::String) version = x->as_string();
    return true;
}

// the signed manifest of an installed engine package
bool installed_by_a_package(const std::string& engine) {
    return exists(join(engine, "jage-export.json")) && exists(join(engine, "jage-export.sig"));
}

}  // namespace

std::string engines_home(std::string_view override_home) {
    if (!override_home.empty()) return normalize(override_home);
    std::string home;
    if (get_env("JAGE_EXPORT_HOME", home) && !home.empty()) return normalize(home);
#if defined(_WIN32)
    // engines are a gigabyte each: the local application data folder, which a roaming profile does not copy
    if (get_env("LOCALAPPDATA", home) && !home.empty()) return join(join(normalize(home), kEngineFolder), kEnginesFolder);
#endif
    return join(engine_data_directory(), kEnginesFolder);
}

std::string installed_engine_program(std::string_view engine_folder) {
#if defined(_WIN32)
    return join(join(engine_folder, "bin"), "jage.exe");
#else
    return join(join(engine_folder, "bin"), "jage");
#endif
}

bool find_pinned_engine(std::string_view home_in, const core::EnginePin& pin, std::string& folder, std::string& full_commit, std::vector<std::string>* several) {
    folder.clear();
    full_commit.clear();
    if (several != nullptr) several->clear();
    if (!pin.present) return false;
    const std::string home = engines_home(home_in);
    std::vector<FileInfo> entries;
    if (!list_directory(home, entries)) return false;
    std::vector<std::string> hits;
    for (const FileInfo& e : entries) {
        if (!e.directory || !core::engine_pin_commit_ok(e.name) || (!pin.commit.empty() && !core::engine_pin_commit_matches(e.name, pin.commit))) continue;
        const std::string engine = join(join(home, e.name), "engine");
        std::string version;
        // an engine its installer did not finish has no manifest yet, and no command uses it
        if (!installed_by_a_package(engine) || !installed_version(engine, version)) continue;
        if (core::engine_pin_names(pin, version, e.name)) hits.push_back(e.name);
    }
    if (const auto same = std::ranges::find(hits, pin.commit); same != hits.end()) hits = {std::string(*same)};
    if (hits.size() != 1) {
        if (several != nullptr) *several = std::move(hits);
        return false;
    }
    folder = join(join(home, hits[0]), "engine");
    full_commit = hits[0];
    return true;
}

core::EnginePinCheck engine_pin_state(const core::EnginePin& pin, std::string_view command_hint, std::string_view override_home) {
    std::string installed_folder, installed_commit;
    std::vector<std::string> several;
    if (pin.present && !core::engine_pin_names(pin, core::version_name(), core::engine_key())) (void)find_pinned_engine(override_home, pin, installed_folder, installed_commit, &several);
    return core::evaluate_engine_pin(pin, core::version_name(), core::engine_key(), core::build_revision(), installed_folder, installed_commit, command_hint, several);
}

bool read_project_engine_pin(std::string_view project_folder, core::EnginePin& out, std::string& error) {
    out = core::EnginePin{};
    error.clear();
    if (project_folder.empty()) return true;
    const std::string file = join(project_folder, "project.json");
    std::string text;
    if (!read_text(file, text)) return true;  // missing project.json is reported by the caller's own open
    core::json::Value doc;
    core::json::ParseError perr;
    if (!core::json::parse(without_utf8_bom(text), doc, perr)) return true;
    return core::parse_engine_pin(doc, out, error);
}

std::string unfinished_file_step(std::string_view project_folder) {
    // the layout is KeptStore's (manual 14, "File transactions")
    const std::string kept = join(join(project_folder, "cache"), "recovery/kept");
    std::vector<FileInfo> open;
    if (project_folder.empty()) return {};
    if (const std::string marks = join(kept, "open"); !list_if_there(marks, open))
        return marks + " cannot be read to its end, so whether a file step of " + std::string(project_folder) + " was cut short is not known: run the command again, and check the disk when it stays";
    const auto member = [](const std::string& file, std::string_view key) {
        std::string text;
        core::json::Value v;
        core::json::ParseError perr;
        if (!read_text(file, text) || !core::json::parse(text, v, perr)) return std::string();
        const core::json::Value* x = v.find(key);
        return x != nullptr && x->type() == core::json::Type::String ? x->as_string() : std::string();
    };
    int waits = 100;  // of 20 ms: every save is a step, and most end at once
    for (const FileInfo& mark : open) {
        const std::string entry = join(kept, mark.name), journal = join(entry, "journal.json");
        const auto missing = [&] { return detail::entry_kind(journal) == detail::EntryKind::Missing; };  // what cannot be looked at is not
        if (missing()) continue;  // it has changed nothing yet
        const auto over = [&] { const std::string state = member(journal, "state"); return state == "done" || state == "undone" || state == "rolled back"; };
        if (over()) continue;
        const std::string running = join(kept, "running.lock"), what = member(join(entry, "state.json"), "what");
        const std::string step = "\"" + (what.empty() ? std::string("A file step") : what) + "\"", half = step + " was not finished when its process ended, so the files of " + std::string(project_folder) + " are half changed. ";
        FileLock lock;
        bool busy = false;
        while (busy = false, exists(running) && !lock.acquire_shared(running, &busy) && busy && waits > 0 && !missing() && !over()) { sleep_ns(20'000'000); --waits; }
        if (missing() || over()) continue;  // it ended while this looked
        if (!lock.held() && busy) return step + " changes files of " + std::string(project_folder) + " at this moment: wait for it and run the command again";
        if (std::string text; !read_text(journal, text)) {
            const std::string why = read_failure(journal);
            return half + "Its journal " + journal + " cannot be read now (" + why + "): see that it can be, then open the project in the editor, which takes the step back. When it never reads again, jage edit project.recover --project " + std::string(project_folder) + " give_up=" + mark.name + " gives the step up";
        }
        if (!lock.held() && exists(running)) return half + "Its lock " + running + " cannot be opened, so only a writable copy of the project can be taken back: open that in the editor";
        return half + "Opening the project in the editor or with jage edit takes it back, and so does jage project update --dry-run --project " + std::string(project_folder);
    }
    return {};
}

bool check_project_engine_pin(std::string_view project_folder, std::string_view command_hint, bool release_build,
                              core::EnginePinCheck& out, std::string& error, std::string_view override_home) {
    out = core::EnginePinCheck{};
    if (error = unfinished_file_step(project_folder); !error.empty()) return false;
    return judge_project_engine_pin(project_folder, command_hint, release_build, out, error, override_home);
}

bool judge_project_engine_pin(std::string_view project_folder, std::string_view command_hint, bool release_build,
                              core::EnginePinCheck& out, std::string& error, std::string_view override_home) {
    out = core::EnginePinCheck{};
    error.clear();
    core::EnginePin pin;
    if (!read_project_engine_pin(project_folder, pin, error)) return false;
    out = engine_pin_state(pin, command_hint, override_home);
    if (out.allowed()) return true;
    if (read_pin_env_ignore()) {
        if (release_build) {
            error = out.message + " (JAGE_ENGINE_PIN=ignore is refused for --release builds)";
            return false;
        }
        out.ignored_by_env = true;
        core::emit(core::Severity::Warning, "platform", "engine pin ignored (JAGE_ENGINE_PIN=ignore): " + out.message);
        return true;
    }
    error = out.message;
    return false;
}

bool check_project_engine_pin(std::string_view project_folder, std::string_view command_hint, std::string& error) {
    core::EnginePinCheck check;
    return check_project_engine_pin(project_folder, command_hint, false, check, error);
}

}  // namespace jage::platform
