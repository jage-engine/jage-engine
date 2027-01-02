// source: own, manual 28 "Bake steps in C#"
#include "bake_steps.hpp"
#include "worker_environment.hpp"

#include <algorithm>
#include <cstdio>
#include <set>
#include "jage/build/zip.hpp"
#include "jage/build/editor_packages.hpp"
#include <map>
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/core/work.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/host.hpp"

namespace jage::build {

std::string extension_record(const std::string& path) {
    char key[17];
    std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(core::fnv1a64(path)));
    return platform::join(platform::join(platform::engine_data_directory(), "projects"), std::string(key) + ".extensions");
}

std::optional<bool> extension_choice(std::string_view folder) {
    const std::string path = platform::canonical_path(folder), file = extension_record(path);
    const platform::EngineRootAccess own(platform::EngineRoot::Preferences, platform::parent_path(file), platform::EngineFolderOnly{});
    std::string answer;
    if (path.empty() || !platform::read_text(file, answer)) return {};
    if (answer == "yes\n" + path) return true;
    if (answer == "no\n" + path) return false;
    return {};
}

namespace detail {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

int bake_worker() {
    std::string request, error;
    std::int32_t result = 1;
    if (core::profile() != core::Profile::Editor || !platform::read_text("request.json", request)) return 1;
    if (!scripting::clr_start(scripting::default_gc_profile(), error) ||
        !scripting::clr_call(scripting::find_script_file("Jage.Editor.dll"), "Jage.Editor.EditorRegistration, Jage.Editor", "Bake", request, result, error)) {
        core::emit(core::Severity::Error, "bake", error);
        return 1;
    }
    return result;
}

namespace {
using Bytes = std::vector<std::uint8_t>;

constexpr std::int64_t kSeconds = 300;
constexpr std::size_t kTail = 4096;

struct Step {
    std::int64_t seconds = kSeconds;
    std::string name, command, cache, assembly, key;
    std::vector<std::string> inputs, outputs;
    std::vector<Bytes> results;
    explicit Step(std::string_view root) : work(platform::ScopedTempDir::private_in(root, "inputs")) {}
    platform::ScopedTempDir work;
    bool hit = false;
};

bool worker(const platform::ScopedTempDir& dir, const std::string& assembly, const Value& commands, const std::string& inputs, std::string& error, std::int64_t seconds = kSeconds) {
    const Value request(Object{{"assembly", Value(assembly)}, {"commands", commands}, {"inputs", Value(inputs)}});
    if (dir.path().empty() || !platform::write_text(dir.child("request.json"), core::json::write(request))) {
        error = "cannot stage the bake request";
        return false;
    }
    constexpr std::string_view args[] = {"build", "--trust-extensions"};
    const std::pair<std::string, std::string> env[] = {{"JAGE_BAKE_WORKER", "1"}};
    const platform::ProcessLimits limits{platform::monotonic_ns() + seconds * 1'000'000'000, kTail};
    platform::ProcessResult result;
    if (platform::run_tied(platform::ProgramClass::Engine, platform::executable_path(), args, result, dir.path(), worker_environment(env), true, limits) &&
        !result.timed_out && result.exit_code == 0 && result.signal == 0) return true;
    if (result.timed_out) {
        const auto& calls = commands.as_array();
        const auto name = inputs.empty() ? std::string("Bake declarations") : calls.front().as_string();
        error = name + " exceeded " + std::to_string(seconds) + " s.";
        if (!inputs.empty()) error += " Raise the step limit in settings.build.bake_timeouts.";
    } else {
        Bytes failure;
        if (platform::read_file_bounded(dir.child("failure.txt"), kTail, failure) && !failure.empty()) error.assign(failure.begin(), failure.end());
        else error = "the editor process stopped during bake (" + std::to_string(result.exit_code) + ")";
    }
    if (!result.stderr_text.empty()) error += "\n" + result.stderr_text;
    if (!result.stdout_text.empty()) error += "\n" + result.stdout_text;
    return false;
}

// Snapshot the editor and its references together so the code that runs is the code in the cache key.
bool prepare(const scene::Project& project, const platform::ScopedTempDir& dir, std::string& assembly, std::string& key, std::string& error) {
    scripting::CodeBuild build;
    build.project = project.resolved_root()->resolved();
    build.editor = true;
    scripting::CodeResult code;
    if (scripting::project_names_assemblies(build.project)) { error = "bake steps need a game built from source. Remove player.assemblies."; return false; }
    if (!scripting::build_project_code(build, code, error)) return false;
    if (!code.editor_error.empty()) { error = code.editor_error; return false; }
    if (code.editor_assembly.empty()) { error = "settings.build.bake_steps needs C# code in editor/"; return false; }
    const std::string folder(platform::parent_path(code.editor_assembly));
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(folder, files)) { error = "cannot list " + folder; return false; }
    std::ranges::sort(files, {}, &platform::FileInfo::name);
    core::Sha256Stream hash;
    hash.update("jage-bake-1\n");
    for (const auto& file : files) {
        if (file.directory || !file.name.ends_with(".dll")) continue;
        Bytes bytes;
        if (!platform::read_file_below(folder, file.name, 1ULL << 31, bytes) || !platform::write_file(dir.child(file.name), bytes)) {
            error = "cannot stage " + file.name + " for baking";
            return false;
        }
        hash.update(core::sha256(file.name).hex());
        hash.update(core::sha256(bytes).hex());
    }
    assembly = dir.child(platform::file_name(code.editor_assembly));
    key = hash.finish().hex();
    return true;
}

bool paths(const Value* field, std::vector<std::string>& names, std::string& error) {
    if (!field || field->type() != Type::Array) { error = "expected a list of file names"; return false; }
    std::set<std::string> seen;
    for (const auto& item : field->as_array()) {
        const auto& name = item.as_string();
        std::string folded, why;
        if (name.empty() || name.size() > ZipTree::kMaxName ||
            !platform::fold_relative(name, folded, why, platform::FolderItself::Refused, platform::PathForm::Windows) || folded != name ||
            name.find('\\') != name.npos || !seen.insert(name).second) {
            error = "use distinct relative file names with forward slashes: '" + name + "' " + why;
            return false;
        }
        names.push_back(name);
    }
    return true;
}

bool inputs(const scene::Project& project, const std::string& engine, Step& step, std::string& error) {
    core::Sha256Stream hash;
    hash.update(engine);
    hash.update(step.key);
    hash.update(core::sha256(step.name).hex());
    for (std::size_t i = 0; i < step.inputs.size(); ++i) {
        const auto& name = step.inputs[i];
        Bytes bytes;
        if (!platform::read_file_below(project.resolved_root()->resolved(), name, 1ULL << 31, bytes)) {
            error = "cannot read bake input '" + name + "' below the project";
            return false;
        }
        if (!platform::write_file(step.work.child("input-" + std::to_string(i)), bytes)) { error = "cannot stage bake input " + name; return false; }
        hash.update(core::sha256(name).hex());
        hash.update(core::sha256(bytes).hex());
    }
    for (const auto& name : step.outputs) hash.update(core::sha256(name).hex());
    step.cache = "build/bake/" + engine.substr(0, 16) + "-" + hash.finish().hex() + ".bake";
    return true;
}

bool cached(const scene::Project& project, Step& step) {
    std::string file, ignored;
    ZipTree archive;
    platform::MappedFile stored;
    if (!project.cache_file(step.cache, file, ignored) || !stored.open(file) || stored.bytes().size() < 32) return false;
    const auto body = stored.bytes().first(stored.bytes().size() - 32);
    if (!std::ranges::equal(core::sha256(body).bytes, stored.bytes().last(32)) ||
        !archive.open_bytes(body, "", ignored) || archive.size() != step.outputs.size()) return false;
    std::vector<Bytes> data;
    for (const auto& name : step.outputs) if (!archive.read(name, data.emplace_back())) return false;
    step.results = std::move(data);
    return true;
}

bool run(const std::string& assembly, Step& step, bool compare, std::string& error) {
    const auto dir = platform::ScopedTempDir::private_in(platform::parent_path(step.work.path()), "result");
    if (!worker(dir, assembly, Value(Array{Value(step.command)}), step.work.path(), error, step.seconds)) return false;
    for (std::size_t i = 0; i < step.outputs.size(); ++i) {
        Bytes bytes;
        if (!platform::read_file(dir.child("output-" + std::to_string(i)), bytes)) { error = "missing output " + step.outputs[i]; return false; }
        if (!compare) step.results.push_back(std::move(bytes));
        else if (bytes != step.results[i]) { error = "--verify-bake: different bytes for '" + step.outputs[i] + "'"; return false; }
    }
    return true;
}

bool publish(const scene::Project& project, Step& step, std::vector<LayoutFile>& files, std::string& error) {
    std::vector<ZipEntry> outputs;
    for (std::size_t i = 0; i < step.outputs.size(); ++i) outputs.push_back({step.outputs[i], std::move(step.results[i])});
    if (!step.hit) {
        Bytes archive;
        std::string file;
        if (!write_zip(outputs, archive, error)) return false;
        const auto digest = core::sha256(archive);
        archive.insert(archive.end(), digest.bytes.begin(), digest.bytes.end());
        if (!project.cache_root()->write_file(step.cache, archive, file, error, true)) return false;
    }
    for (auto& entry : outputs) files.push_back({"baked/" + entry.name, "data", {}, std::move(entry.data), false});
    return true;
}
}  // namespace

bool bake_steps(const scene::Project& project, const BuildOptions& options, std::vector<LayoutFile>& files,
                std::vector<std::string>& notes, std::string& error) {
    const auto* build = project.settings().find("build");
    const auto* commands = build ? build->find("bake_steps") : nullptr;
    if (!commands) return true;
    if (commands->type() != Type::Array) { error = "settings.build.bake_steps needs an array of command names"; return false; }
    if (commands->as_array().empty()) return true;
    if (core::profile() != core::Profile::Editor) { error = "bake steps need the editor profile of jage"; return false; }
    if (!options.trust_extensions || (core::mcp_call() && extension_choice(project.folder()) != true)) {
        error = "Bake steps need trusted editor code. Choose Tools > Trust Editor Extensions or run jage build with --trust-extensions for this project.";
        return false;
    }
    std::set<std::string> names;
    for (const auto& command : commands->as_array()) {
        if (command.type() != Type::String || command.as_string().empty() || !names.insert(command.as_string()).second) {
            error = "use distinct command names in settings.build.bake_steps";
            return false;
        }
    }
    const auto* limits = build->find("bake_timeouts");
    if (limits) {
        if (limits->type() != Type::Object) { error = "settings.build.bake_timeouts needs an object of command names and seconds"; return false; }
        for (const auto& [name, value] : limits->as_object()) {
            if (!names.contains(name) || value.type() != Type::Int || value.as_int() <= 0 || value.as_int() > 86400) {
                error = "settings.build.bake_timeouts: use a listed step and 1 to 86400 whole seconds for '" + name + "'";
                return false;
            }
        }
    }
    core::Work work("Prepare bake steps");
    scripting::Toolchain tools;
    if (!scripting::find_csharp(tools, error)) return false;
    const auto engine = core::sha256(core::engine_key() + "\n" + tools.runtime_version).hex();
    std::string folder;
    if (!project.cache_file("build", folder, error)) return false;
    const auto stage = platform::ScopedTempDir::private_in(folder, "bake-run");
    if (stage.path().empty()) { error = "cannot create the bake folder in cache/build"; return false; }
    struct Unit {
        explicit Unit(std::string_view root) : dir(platform::ScopedTempDir::private_in(root, "code")) {}
        platform::ScopedTempDir dir;
        std::string assembly, key;
        Array calls;
        std::vector<std::size_t> indices;
    };
    std::map<std::string, Unit> units;
    std::vector<Step> steps;
    for (const auto& item : commands->as_array()) {
        auto& step = steps.emplace_back(stage.path());
        if (step.work.path().empty()) { error = "cannot stage bake inputs"; return false; }
        step.name = item.as_string();
        if (const auto* limit = limits ? limits->find(step.name) : nullptr) step.seconds = limit->as_int();
        const auto colon = step.name.find(':');
        const auto pin = colon == step.name.npos ? std::string() : step.name.substr(0, colon);
        step.command = colon == step.name.npos ? step.name : step.name.substr(colon + 1);
        if (colon == 0 || step.command.empty()) { error = "expected name/version:command in bake_steps"; return false; }
        auto& unit = units.try_emplace(pin, stage.path()).first->second;
        if (unit.dir.path().empty()) { error = "cannot stage bake code"; return false; }
        unit.calls.emplace_back(step.command);
        unit.indices.push_back(steps.size() - 1);
    }
    Array declarations(steps.size());
    for (auto& [pin, unit] : units) {
        if (pin.empty()) {
            if (!prepare(project, unit.dir, unit.assembly, unit.key, error)) return false;
        } else {
            const auto at = pin.find('/');
            if (at == pin.npos || at + 1 == pin.size()) { error = "pin the bake package as name/version:command"; return false; }
            const auto package = editor_package(pin.substr(0, at), pin.substr(at + 1));
            if (!package.error.empty()) { error = "Bake needs " + pin + ". " + package.error; return false; }
            unit.assembly = unit.dir.child("tools.dll");
            if (unit.dir.path().empty() || !platform::write_file(unit.assembly, package.bytes)) { error = "cannot stage " + pin; return false; }
            unit.key = core::sha256(pin + "/" + std::string(core::fp_config_id()) + "/" + core::sha256(package.bytes).hex()).hex();
        }
        if (!worker(unit.dir, unit.assembly, Value(unit.calls), {}, error)) { if (!pin.empty()) error = pin + ": " + error; return false; }
        std::string text;
        Value rows;
        core::json::ParseError why;
        if (!platform::read_text(unit.dir.child("result.json"), text) || !core::json::parse(text, rows, why) ||
            rows.type() != Type::Array || rows.as_array().size() != unit.calls.size()) { error = "missing bake declarations. Rebuild the editor code."; return false; }
        for (std::size_t i = 0; i < unit.indices.size(); ++i) {
            const auto index = unit.indices[i];
            steps[index].assembly = unit.assembly;
            steps[index].key = unit.key;
            declarations[index] = std::move(rows.as_array()[i]);
        }
    }
    std::set<std::string> written;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        auto& step = steps[i];
        const auto& row = declarations[i];
        if (!paths(row.find("inputs"), step.inputs, error) || !paths(row.find("outputs"), step.outputs, error)) { error = step.name + ": " + error; return false; }
        if (step.outputs.empty()) { error = step.name + ": declare at least one output in Outputs"; return false; }
        for (auto name : step.outputs) {
            for (char& ch : name) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            if (!written.insert(name).second) { error = step.name + ": two bake outputs name '" + name + "'"; return false; }
        }
        if (!inputs(project, engine, step, error)) { error = step.name + ": " + error; return false; }
    }
    for (const auto& path : written)
        for (auto at = path.find('/'); at != path.npos; at = path.find('/', at + 1))
            if (written.contains(path.substr(0, at))) { error = "a bake output is also a folder of " + path; return false; }
    for (auto& step : steps) {
        work.step("Bake " + step.name);
        step.hit = !options.verify_bake && !options.clean && cached(project, step);
        if (!step.hit && !run(step.assembly, step, false, error)) { error = step.name + ": " + error; return false; }
    }
    if (options.verify_bake) {
        for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
            work.step("Verify " + it->name);
            if (!run(it->assembly, *it, true, error)) { error = it->name + ": " + error; return false; }
        }
    }
    for (auto& step : steps) {
        if (!publish(project, step, files, error)) { error = step.name + ": " + error; return false; }
        notes.push_back("bake " + step.name + (step.hit ? " cached" : options.verify_bake ? " verified" : " built"));
    }
    std::ranges::sort(files, {}, &LayoutFile::path);
    return true;
}
}  // namespace detail
}  // namespace jage::build
