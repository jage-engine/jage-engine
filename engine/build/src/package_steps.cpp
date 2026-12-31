#include "package_steps.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "layout_paths.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/release_key.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/secret.hpp"
#include "jage/scene/project.hpp"

namespace jage::build {
namespace {
using core::json::Type;
using core::json::Value;

std::string member(const Value& object, std::string_view key) {
    const Value* value = object.find(key);
    return value != nullptr && value->type() == Type::String ? value->as_string() : std::string();
}

const Value* dotted(const Value* at, std::string_view path) {
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        at = at->find(path.substr(0, dot));
        if (dot == std::string_view::npos) break;
        path.remove_prefix(dot + 1);
    }
    return at;
}

std::string skip_reason(const Value& step, const scene::Project& project, const BuildOptions& options) {
    if (const Value* platforms = step.find("platforms"); platforms != nullptr) {
        if (platforms->type() != Type::Array) return "platforms must be an array";
        if (std::ranges::none_of(platforms->as_array(), [&](const Value& x) { return x.type() == Type::String && x.as_string() == options.platform; })) return "platform " + options.platform + " is absent from platforms";
    }
    const std::string role = member(step, "role"), storefront = member(step, "storefront"), setting = member(step, "setting");
    if (!role.empty() && role != (options.server ? "server" : "client")) return "requires the " + role + " role";
    if (!storefront.empty() && storefront != options.storefront) return "requires storefront " + storefront;
    if (!setting.empty()) {
        const bool store = std::string_view(setting).starts_with("store.");
        const Value* at = store ? project.stores().find(options.storefront) : &project.settings();
        std::string_view path(setting);
        if (path.starts_with("settings.")) path.remove_prefix(9);
        else if (store) path.remove_prefix(6);
        at = dotted(at, path);
        if (at == nullptr) return "missing setting " + setting;
        if (at->type() != Type::Bool) return "setting " + setting + " is not a boolean";
        if (!at->as_bool()) return "setting " + setting + " is false";
    }
    return {};
}

bool path_of(const assets::GamePackage& package, std::string_view reference, std::string& source, std::string& error) {
    if (reference.starts_with("tool:")) return package_tool_file(package, reference, {}, source, error);
    if (!assets::native_path_rule(reference).empty()) { error = "package " + package.name + " names an invalid source " + std::string(reference); return false; }
    platform::ResolvedRoot root(package.folder);
    if (!root.inside(reference, source, error)) { error = "package " + package.name + ": " + error; return false; }
    return true;
}

bool overlaps(std::string_view a, std::string_view b) {
    if (a.size() > b.size()) std::swap(a, b);
    return (a.size() == b.size() || b[a.size()] == '/') && same_file_name(a, b.substr(0, a.size()));
}

bool output_path(std::string_view path, std::string_view cls, const std::vector<LayoutFile>& files, std::string& error,
                 std::string_view layout, const ExportJob* job) {
    std::string folded;
    std::string_view relative = path;
    for (const LayoutForm& form : layout_forms())
        if (path.starts_with(form.code_step)) { relative.remove_prefix(form.code_step.size()); break; }
    if (!detail::parent_step_allowed(layout, path) || !platform::fold_relative(relative, folded, error, platform::FolderItself::Refused, platform::PathForm::Windows) ||
        folded != relative || !assets::native_path_rule(relative).empty() ||
        (cls != "code" && cls != "data" && cls != "meta")) {
        error = "a package build step names an invalid output path or class: " + std::string(path);
        return false;
    }
    const auto reserved = [&](std::string_view name) { return overlaps(path, name); };
    if (reserved("manifest.json") || reserved("manifest.sig") || reserved(".jage-build") || reserved(".jage-build.lock") ||
        (job != nullptr && job->reserved(path)) ||
        std::ranges::any_of(files, [&](const LayoutFile& file) { return reserved(file.path); })) {
        error = "a package build step writes " + std::string(path) + ", which the build already writes";
        return false;
    }
    return true;
}

std::string expand(std::string_view text, const scene::Project& project, const BuildOptions& options, std::string_view product, std::string_view executable, std::string_view scratch) {
    const std::pair<std::string_view, std::string_view> values[] = {{"product", product}, {"platform", options.platform}, {"storefront", options.storefront}, {"executable", executable}, {"scratch", scratch}};
    std::string result;
    for (std::size_t at = 0; at < text.size();) {
        if (text.substr(at, 2) != "${") { result += text[at++]; continue; }
        const std::size_t end = text.find('}', at + 2);
        if (end == std::string_view::npos) { result += text[at++]; continue; }
        const std::string_view key = text.substr(at + 2, end - at - 2);
        bool found = false;
        for (const auto& [name, value] : values)
            if (key == name) { result += value; found = true; break; }
        if (!found && (key.starts_with("setting.") || key.starts_with("store."))) {
            const bool store = key.starts_with("store.");
            const Value* value = store ? project.stores().find(options.storefront) : &project.settings();
            value = dotted(value, key.substr(store ? 6 : 8));
            if (value != nullptr && !value->is_null() && value->type() != Type::Object && value->type() != Type::Array) {
                if (value->type() == Type::String) result += value->as_string();
                else {
                    auto scalar = core::json::write(*value);
                    if (scalar.ends_with('\n')) scalar.pop_back();
                    result += scalar;
                }
                found = true;
            }
        }
        if (!found) result += text.substr(at, end - at + 1);
        at = end + 1;
    }
    return result;
}

Value expand_json(const Value& value, const scene::Project& project, const BuildOptions& options, std::string_view product, std::string_view executable) {
    if (value.type() == Type::String) return Value(expand(value.as_string(), project, options, product, executable, {}));
    if (value.type() == Type::Array) {
        core::json::Array rows;
        for (const Value& row : value.as_array()) rows.push_back(expand_json(row, project, options, product, executable));
        return Value(std::move(rows));
    }
    if (value.type() == Type::Object) {
        core::json::Object rows;
        for (const auto& [key, row] : value.as_object()) rows.emplace_back(key, expand_json(row, project, options, product, executable));
        return Value(std::move(rows));
    }
    return value;
}

// What this build was given as a key: --signing-key and --pack-key, and every value of the exporter's options (a keystore, a password's file or variable).
std::vector<std::string> key_references(const BuildOptions& options) {
    std::vector<std::string> references = options.key_sources;
    for (const auto& [name, value] : options.exporter_options) {
        if (value.empty() || value == "on") continue;
        references.push_back("env:" + value);
        if (platform::is_regular_file(value)) references.push_back("file:" + value);
    }
    return references;
}

bool protected_file(const BuildOptions& options, std::string_view path);

bool add_copy(const BuildOptions& options, const assets::GamePackage& package, const Value& step, std::vector<LayoutFile>& files, PackageBuildStep& report, std::string& error, std::string_view layout, const ExportJob* job) {
    const std::string from = member(step, "from"), to = member(step, "to"), cls = member(step, "class");
    if (from.empty() || !output_path(to, cls, files, error, layout, job)) return false;
    std::string source;
    if (!path_of(package, from, source, error) || !platform::exists(source)) { if (error.empty()) error = "package " + package.name + " has no build step source " + from; return false; }
    if (protected_file(options, source)) { error = "a build key cannot be a package input"; return false; }
    const Value* executable = step.find("executable");
    LayoutFile file{to, cls, source, {}, false};
    file.executable = executable != nullptr && executable->type() == Type::Bool && executable->as_bool();
    files.push_back(std::move(file));
    report.files.push_back(to);
    return true;
}

bool add_write(const scene::Project& project, const BuildOptions& options, std::string_view product, std::string_view executable, const Value& step,
               std::vector<LayoutFile>& files, PackageBuildStep& report, std::string& error, std::string_view layout, const ExportJob* job) {
    const std::string to = member(step, "to"), cls = member(step, "class");
    if (!output_path(to, cls, files, error, layout, job)) return false;
    const Value* json = step.find("json");
    const Value* text = step.find("text");
    if ((json == nullptr) == (text == nullptr) || (text != nullptr && text->type() != Type::String)) { error = "a write step needs text or json"; return false; }
    const std::string written = json != nullptr ? core::json::write(expand_json(*json, project, options, product, executable))
                                                : expand(text->as_string(), project, options, product, executable, {});
    if (written.find("${") != std::string::npos) { error = "a write step names a value absent from project or store settings"; return false; }
    files.push_back(LayoutFile{to, cls, {}, std::vector<std::uint8_t>(written.begin(), written.end()), false});
    report.files.push_back(to);
    return true;
}

bool content_hash(const std::string& folder, std::string& hash, std::string& error) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(folder, files)) { error = "cannot list " + folder; return false; }
    std::ranges::sort(files, {}, &platform::FileInfo::name);
    const bool project = std::ranges::any_of(files, [](const auto& file) { return !file.directory && file.name.ends_with(".csproj"); });
    core::json::Array entries;
    for (const auto& file : files) {
        if (assets::csharp_build_leaves_out(file.name, file.directory, project)) continue;
        const auto path = platform::join(folder, file.name);
        if (file.link) { error = "package approval cannot follow links: " + path; return false; }
        std::string digest;
        if (file.directory) {
            if (!content_hash(path, digest, error)) return false;
        } else {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(path, bytes)) { error = "cannot hash " + path; return false; }
            digest = core::sha256(bytes).hex();
        }
        entries.emplace_back(core::json::Array{Value(file.name), Value(file.directory), Value(digest)});
    }
    hash = core::sha256(core::json::write(Value(std::move(entries)))).hex();
    return true;
}

bool protected_file(const BuildOptions& options, std::string_view path) {
    const auto full = platform::resolved_path(path);
    if (full.empty()) return false;
    const auto keys = release_key_folder();
    if (!keys.empty()) {
        const auto directory = platform::resolved_path(keys);
        if (!directory.empty() && overlaps(directory, full)) return true;
    }
    for (const std::string& ref : key_references(options)) {
        if (!ref.starts_with("file:")) continue;
        const auto key = std::string_view(ref).substr(5);
        platform::FileIdentity a{}, b{};
        if (same_file_name(full, platform::resolved_path(key)) ||
            (platform::file_identity(key, a) && platform::file_identity(path, b) && a == b)) return true;
    }
    return false;
}

bool reserved_source(const BuildOptions& options, std::string_view source) {
    if (source.starts_with("file:")) return protected_file(options, source.substr(5));
    if (!source.starts_with("env:")) return true;
    return platform::is_engine_secret_variable(source.substr(4)) ||
           std::ranges::any_of(key_references(options), [&](const std::string& ref) { return same_file_name(ref, source); });
}

bool protected_argument(const BuildOptions& options, std::string_view text) {
    if (text.starts_with("env:") || text.starts_with("file:")) return true;
    if (!options.signing_key.empty() && text.contains(options.signing_key)) return true;
    for (const std::string& ref : key_references(options))
        if (ref.starts_with("file:") && text.contains(platform::absolute_path(std::string_view(ref).substr(5)))) return true;
    for (std::size_t i = 0; i + 64 <= text.size() && !options.pack_keys.empty(); ++i) {
        PackKey parsed{};
        const platform::WipeOnExit clear(parsed.data(), parsed.size());
        if (parse_key(text.substr(i, 64), parsed))
            for (const auto& entry : options.pack_keys) if (parsed == entry.second) return true;
    }
    const auto eq = text.find('=');
    return protected_file(options, eq == std::string_view::npos ? text : text.substr(eq + 1));
}

// What a yes covered: the bytes of each explicit input; empty for a package the invocation allows by name.
struct Approval {
    bool given = false;
    std::map<std::string, std::string, std::less<>> inputs;
};

bool approved(const assets::GamePackage& package, const scene::Project& project, const BuildOptions& options, std::string_view product, std::string_view executable, Approval& approval, std::string& error) {
    if (std::ranges::find(options.allow_package_steps, package.name) != options.allow_package_steps.end()) return true;
    std::string tree, path;
    if (!content_hash(package.folder, tree, error)) return false;
    const auto root = platform::canonical_path(project.folder());
    const auto home = export_home();
    if (root.empty() || home.empty()) { error = "cannot locate the project or the user tool home"; return false; }
    const auto project_root = project.resolved_root();
    if (!project_root || platform::ResolvedRoot(home).within(*project_root)) {
        error = "the user tool home must live outside the project";
        return false;
    }
    const auto directory = platform::join(home, "package-approvals");
    if (!platform::create_private_directories(directory)) { error = "cannot create the private approval directory"; return false; }
    const platform::ResolvedRoot approvals(directory);
    if (approvals.resolved().empty() || approvals.within(*project_root)) { error = "package approvals must live outside the project"; return false; }
    core::json::Array values;
    for (const auto& step : package.build_steps.as_array()) {
        const auto input = [&](const Value& item) {
            const auto from = member(item, "from");
            if (from.empty() || from.starts_with("tool:")) return true;
            std::string source;
            std::vector<std::uint8_t> bytes;
            if (!path_of(package, from, source, error) || protected_file(options, source) || !platform::read_file(source, bytes)) {
                error = "cannot approve package input " + from;
                return false;
            }
            values.emplace_back(core::sha256(bytes).hex());
            approval.inputs[source] = values.back().as_string();
            return true;
        };
        if (!skip_reason(step, project, options).empty()) continue;
        values.emplace_back(member(step, "name"));
        if (!input(step)) return false;
        if (const auto* inputs = step.find("inputs"); inputs && inputs->type() == Type::Array)
            for (const auto& item : inputs->as_array()) if (!input(item)) return false;
        if (const auto* args = step.find("args"); args && args->type() == Type::Array)
            for (const auto& arg : args->as_array()) if (arg.type() == Type::String)
                values.emplace_back(expand(arg.as_string(), project, options, product, executable, "<scratch>"));
    }
    const auto hash = core::sha256(tree + core::json::write(package.build_steps) + core::json::write(package.tool_parts) + core::json::write(Value(std::move(values)))).hex();
    const auto identity = package.name + " " + package.version + " " + hash;
    const auto record = core::sha256(core::json::write(Value(core::json::Array{Value(root), Value(identity)}))).hex() + ".approval";
    if (!approvals.inside(record, path, error)) return false;
    std::string saved;
    if (platform::read_text(path, saved) && saved == identity) return true;
    if (!options.confirm_package) { error = "run steps need approval in a terminal or --allow-package-steps " + package.name; return false; }
    if (!options.confirm_package(identity)) { error = "run steps were not approved; --allow-package-steps " + package.name + " approves them for one build"; return false; }
    if (!approvals.write_file(record, {reinterpret_cast<const std::uint8_t*>(identity.data()), identity.size()}, path, error)) return false;
    return true;
}

bool add_run(Approval& approval, const assets::GamePackage& package, const scene::Project& project, const BuildOptions& options, std::string_view product, std::string_view executable,
             const Value& step, std::vector<LayoutFile>& files, PackageBuildStep& report, std::string& error, std::string_view layout, const ExportJob* job) {
    const std::string tool = member(step, "tool");
    std::string program;
    if (!tool.starts_with("tool:") || !package_tool_file(package, tool, {}, program, error)) { if (error.empty()) error = "a run step needs a pinned tool"; return false; }
    if (protected_file(options, program)) { error = "a build key cannot be a package tool"; return false; }
    const Value* args = step.find("args"), *outputs = step.find("outputs");
    const Value* seconds = step.find("seconds");
    if (args == nullptr || args->type() != Type::Array || outputs == nullptr || outputs->type() != Type::Array || outputs->as_array().empty() ||
        seconds == nullptr || seconds->type() != Type::Int || seconds->as_int() < 1 || seconds->as_int() > 600) { error = "a run step needs args, outputs and a time limit from 1 to 600 seconds"; return false; }
    std::array<std::uint8_t, 16> nonce{};
    if (!platform::secure_random(nonce)) { error = "cannot name the private package step folder"; return false; }
    platform::ScopedTempDir scratch("package-step-" + core::sha256(nonce).hex(), false);
    if (!platform::create_private_directories(scratch.path())) { error = "cannot create the private package step folder"; return false; }
    platform::ResolvedRoot root(scratch.path());
    const Value* inputs = step.find("inputs");
    if (inputs != nullptr && inputs->type() != Type::Array) { error = "run inputs must be a list"; return false; }
    std::vector<std::string> arguments;
    for (const Value& arg : args->as_array()) {
        if (arg.type() != Type::String || arg.as_string().starts_with("env:") || arg.as_string().starts_with("file:")) { error = "run arguments must be text without secrets"; return false; }
        std::string expanded = expand(arg.as_string(), project, options, product, executable, scratch.path());
        if (expanded.find("${") != std::string::npos) { error = "a run step names a value absent from project or store settings"; return false; }
        if (protected_argument(options, expanded)) { error = "run arguments cannot name build keys or secret references"; return false; }
        arguments.push_back(std::move(expanded));
    }
    ToolOptions tool_options;
    tool_options.environment = platform::system_environment();
    for (const char* name : {"TMPDIR", "TEMP", "TMP"}) tool_options.environment.emplace_back(name, scratch.path());
    tool_options.working_directory = scratch.path();
    tool_options.exact_environment = true;
    struct WipeEnvironment {
        ToolOptions& options;
        ~WipeEnvironment() { for (auto& entry : options.environment) platform::wipe(entry.second); }
    } wipe{tool_options};
    tool_options.keep = 8192;
    const Value* environment = step.find("environment");
    if (environment != nullptr) {
        if (environment->type() != Type::Object) { error = "run environment must be an object"; return false; }
        tool_options.environment.reserve(tool_options.environment.size() + environment->as_object().size());
        for (const auto& [name, source] : environment->as_object()) {
            if (source.type() != Type::String) { error = "run environment values must be secret references"; return false; }
            const std::string_view ref = source.as_string();
            if (platform::is_engine_secret_variable(name) || reserved_source(options, ref)) {
                error = "a package cannot use an engine secret variable or a key given to this build";
                return false;
            }
            if (!platform::is_secret_source(ref)) { error = "run environment needs env: or file: references"; return false; }
            if (platform::is_system_variable(name) || (ref.starts_with("env:") && platform::is_system_variable(ref.substr(4)))) {
                error = "a run step already gets the system's variables: take " + name + " out of its environment";
                return false;
            }
        }
    }
    core::json::Array command{Value(program)};
    for (const auto& arg : arguments) command.emplace_back(arg);
    core::json::Object description{{"package", Value(package.name)}, {"step", Value(report.name)}, {"command", Value(std::move(command))}};
    if (environment) description.emplace_back("sources", *environment);
    const auto line = core::json::write_line(Value(std::move(description)));
    if (options.show_package_command) options.show_package_command(line);
    else core::emit(core::Severity::Info, "build", line);
    if (!approval.given && !approved(package, project, options, product, executable, approval, error)) return false;
    approval.given = true;
    for (std::size_t i = 0; inputs != nullptr && i < inputs->as_array().size(); ++i) {
        const std::string from = member(inputs->as_array()[i], "from"), to = member(inputs->as_array()[i], "to");
        std::string source, target;
        std::vector<std::uint8_t> bytes;
        if (!path_of(package, from, source, error) || protected_file(options, source) || !root.inside(to, target, error) || !platform::read_file(source, bytes) ||
            !platform::create_directories(platform::parent_path(target)) || !platform::write_file(target, bytes)) {
            if (error.empty()) error = "cannot stage input " + from + " of package " + package.name;
            return false;
        }
        if (const auto seen = approval.inputs.find(source); seen != approval.inputs.end() && seen->second != core::sha256(bytes).hex()) {
            error = "input " + from + " changed after the run steps were approved";
            return false;
        }
    }
    // the answer may have taken minutes: the pinned file is hashed again before it starts
    if (!package_tool_file(package, tool, {}, program, error)) return false;
    if (environment != nullptr) {
        for (const auto& [name, source] : environment->as_object()) {
            auto& entry = tool_options.environment.emplace_back(name, std::string());
            if (!platform::read_secret("run environment", source.as_string(), entry.second, error)) return false;
        }
    }
    ToolRun run;
    const platform::WipeOnExit clear_output(run.output), clear_stdout(run.stdout_text);
    if (!run_tool(platform::ProgramClass::ProjectBuild, program, arguments, static_cast<int>(seconds->as_int()), run, error, tool_options) || run.exit_code != 0) {
        if (environment != nullptr && !environment->as_object().empty()) {
            platform::wipe(error);
            error = run.timed_out ? "tool timed out" : "tool exited " + std::to_string(run.exit_code);
        } else if (error.empty()) error = "tool exited " + std::to_string(run.exit_code) + ": " + last_line(run.output);
        return false;
    }
    for (const Value& output : outputs->as_array()) {
        const std::string from = member(output, "from"), to = member(output, "to"), cls = member(output, "class");
        std::string source;
        if (!root.inside(from, source, error) || !output_path(to, cls, files, error, layout, job)) return false;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(source, bytes)) { error = "package " + package.name + " step " + report.name + " left no output " + from; return false; }
        const Value* flag = output.find("executable");
        files.push_back(LayoutFile{to, cls, {}, std::move(bytes), flag != nullptr && flag->type() == Type::Bool && flag->as_bool()});
        report.files.push_back(to);
    }
    return true;
}
}

bool package_steps_allowed(const Value* steps, std::string_view package, std::string& error) {
    if (!core::mcp_call() || steps == nullptr || steps->type() != Type::Array) return true;
    for (const auto& step : steps->as_array()) {
        if (member(step, "kind") != "run") continue;
        error = "MCP cannot install or build a package with run steps: " + std::string(package);
        return false;
    }
    return true;
}

bool run_package_steps(std::span<const assets::GamePackage> closure, const scene::Project& project, const BuildOptions& options,
                       std::string_view product, std::string_view executable, std::vector<LayoutFile>& files,
                       std::vector<PackageBuildStep>& report, std::string& error, std::string_view layout, const ExportJob* job,
                       std::vector<std::string>* notes) {
    for (const auto& package : closure)
        if (!package_steps_allowed(&package.build_steps, package.name, error)) return false;
    std::set<std::string> names;
    for (const assets::GamePackage& package : closure) {
        if (package.build_steps.is_null()) continue;
        if (package.build_steps.type() != Type::Array) { error = "package " + package.name + " build_steps is no list"; return false; }
        Approval approval;
        for (const Value& step : package.build_steps.as_array()) {
            const std::string name = member(step, "name"), kind = member(step, "kind");
            if (name.empty() || !names.insert(package.name + "/" + name).second || (kind != "copy" && kind != "write" && kind != "run")) {
                error = "package " + package.name + " has an invalid or duplicate build step";
                return false;
            }
            if (const std::string reason = skip_reason(step, project, options); !reason.empty()) {
                if (notes != nullptr) notes->push_back("skipped package step " + package.name + "/" + name + ": " + reason);
                continue;
            }
            PackageBuildStep row{package.name, name, kind, {}};
            const bool okay = kind == "copy" ? add_copy(options, package, step, files, row, error, layout, job)
                              : kind == "write" ? add_write(project, options, product, executable, step, files, row, error, layout, job)
                                                : add_run(approval, package, project, options, product, executable, step, files, row, error, layout, job);
            if (!okay) { error = "package " + package.name + " step " + name + ": " + error; return false; }
            report.push_back(std::move(row));
        }
    }
    return true;
}
}
