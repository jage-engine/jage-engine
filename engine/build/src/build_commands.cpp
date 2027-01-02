// jage build, jage patch, jage packs, jage verify, jage release and the build probe (manual 28).
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/engine_mark.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/build/macos_seal.hpp"
#include "jage/build/patch.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/player_list.hpp"
#include "jage/build/publish.hpp"
#include "jage/build/release_key.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/build/steam.hpp"
#include "jage/core/command.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/thread.hpp"
#include "jage/scene/project.hpp"
#include "bake_steps.hpp"
#include "jage/core/mcp_caller.hpp"
#include "build_talk.hpp"
#include "shader_census.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    return buf;
}

bool number(std::string_view s, std::uint64_t& out) {
    out = 0;
    if (s.empty()) return false;
    for (const char c : s) { if (c < '0' || c > '9') return false; out = out * 10 + static_cast<std::uint64_t>(c - '0'); }
    return true;
}

// `jage build` of `args` with --device before the app's own arguments, as this system's shell takes it
std::string line_with_device(std::span<const std::string_view> args, std::string_view id) {
    std::vector<std::string> words{"build"};
    const auto dash = std::find(args.begin(), args.end(), "--");
    for (auto a = args.begin(); a != dash; ++a) if (*a != "--progress") words.emplace_back(*a);
    if (!id.empty()) words.insert(words.end(), {"--device", std::string(id)});
    else std::erase(words, "--json");
    words.insert(words.end(), dash, args.end());
#if defined(_WIN32)
    std::string line = "jage";
    for (const std::string& w : words) line += w.empty() || w.find_first_of(" &|<>^") != std::string::npos ? " \"" + w + "\"" : " " + w;
    return line;
#else
    return command_line("jage", words);
#endif
}

// What an estimate has to hold beside the store's budgets.
struct PatchGate {
    bool expect_zero = false, engine_only = false, code_only = false;
    std::uint64_t max_bytes = 0;
};

int print_patch_report(const PatchReport& r, bool json, const PatchGate& gate) {
    const std::uint64_t limit = gate.max_bytes != 0 ? gate.max_bytes : PatchReport::kCodeModulePatchBudget;
    std::string code_only_error;
    const bool code_ok = !gate.code_only || r.code_only_ok(limit, &code_only_error);
    const bool max_ok = gate.code_only || gate.max_bytes == 0 || r.download <= gate.max_bytes;
    const bool engine_ok = !gate.engine_only || r.engine_only_ok();
    if (json) {
        Value out = r.json();
        if (gate.code_only) {
            out.set("code_only_ok", Value(code_ok));
            out.set("code_only_limit", Value(limit));
            if (!code_ok) out.set("code_only_error", Value(code_only_error));
        } else if (gate.max_bytes != 0) {
            out.set("max_bytes", Value(gate.max_bytes));
            out.set("within_max_bytes", Value(max_ok));
        }
        std::printf("%s\n", core::json::write(out).c_str());
    } else {
        std::printf("%s", r.text().c_str());
        if (!code_ok) std::printf("code-only patch check failed: %s\n", code_only_error.c_str());
        else if (!max_ok) std::printf("patch download %" PRIu64 " bytes exceeds --max-bytes %" PRIu64 "\n", r.download, gate.max_bytes);
        if (!engine_ok) {
            std::printf("engine-only patch check failed:");
            if (r.runtime + r.meta > PatchReport::kEngineOnlyPatchBudget) std::printf(" the runtime and the manifest exceed %s;", mib(PatchReport::kEngineOnlyPatchBudget).c_str());
            if (r.code > 0) std::printf(" game code changed;");
            if (r.content > 0 || r.changed_content > 0 || !r.changed_packages.empty()) std::printf(" content changed;");
            if (!r.changed_derivations.empty()) std::printf(" %zu derivations changed (%zu affected inputs);", r.changed_derivations.size(), r.affected_inputs.size());
            if (!r.within_budget) std::printf(" over the patch budget;");
            std::printf("\n");
        }
        if (gate.expect_zero && r.download > 0) std::printf("expected a zero delta: the two builds differ\n");
    }
    const bool zero_ok = !gate.expect_zero || r.download == 0;
    return code_ok && max_ok && engine_ok && zero_ok && r.within_budget ? 0 : 1;
}

int estimate_and_print(std::string_view base, std::string_view next, Store store, bool json, const PatchGate& gate = {}, bool trust_manifests = false) {
    ChunkIndex a, b;
    std::string error;
    const bool indexed = trust_manifests ? index_builds(base, next, a, b, error) : index_build(next, 0, b, error) && index_build(base, b.chunk, a, error);
    if (!indexed) { std::printf("%s\n", error.c_str()); return 2; }
    PatchReport r;
    if (!estimate_patch(a, b, platform::is_directory(next) ? next : std::string_view(), store, r, error)) { std::printf("%s\n", error.c_str()); return 2; }
    return print_patch_report(r, json, gate);
}

// an option one of the exporters declares or refuses; refused: the reason, said before the value after it is read
const ExporterOption* exporter_option(std::string_view arg, std::string_view& refused) {
    if (!arg.starts_with("--")) return nullptr;
    const std::string_view name = arg.substr(2);
    for (const Exporter* e : exporters()) {
        for (const ExporterOption& o : e->options()) if (o.name == name) return &o;
        const RefusedOptions r = e->refused();
        if (std::find(r.names.begin(), r.names.end(), name) != r.names.end()) { refused = r.reason; return nullptr; }
    }
    return nullptr;
}

core::OptionKind exporter_option_kind(std::string_view arg) {
    std::string_view refused;
    const ExporterOption* option = exporter_option(arg, refused);
    if (!option) return core::OptionKind::Unknown;
    return option->value.empty() ? core::OptionKind::Flag : option->kind;
}

// jage build info: which engine made a built game, from its manifest and its engine marks
int cmd_build_info(std::span<const std::string_view> args) {
    std::string path;
    bool json = false;
    for (const std::string_view a : args) {
        if (a == "--json") json = true;
        else if (!a.starts_with("--") && path.empty()) path = std::string(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (path.empty()) { std::printf("usage: jage build info <build folder | package> [--json]\n"); return 2; }
    GameInfo g;
    std::string error;
    if (!read_game_info(path, g, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array marks;
        for (const EngineMark& m : g.marks) marks.emplace_back(Object{{"file", Value(m.file)}, {"engine", Value(m.engine)}, {"version", Value(m.version)}});
        std::printf("%s\n", core::json::write(Value(Object{{"product", Value(g.product)}, {"version", Value(g.version)}, {"platform", Value(g.platform)}, {"profile", Value(g.profile)},
                                                           {"build", Value(g.build)}, {"engine", Value(g.engine)}, {"release_key", Value(g.release_key)}, {"marks", Value(std::move(marks))}})).c_str());
        return 0;
    }
    if (!g.build.empty()) std::printf("%s %s for %s, build %s\n", g.product.c_str(), g.version.c_str(), g.platform.c_str(), g.build.substr(0, 12).c_str());
    for (const EngineMark& m : g.marks) std::printf("%s %s in %s\n", m.engine.c_str(), m.version.c_str(), m.file.c_str());
    if (!g.release_key.empty()) std::printf("its player trusts the release key %s\n", g.release_key.c_str());
    if (g.marks.empty()) std::printf("%.*s %s in the manifest, no engine mark in the files\n", static_cast<int>(core::kProductName.size()), core::kProductName.data(), g.engine.c_str());
    return 0;
}

// jage build variants: per-material shader variant counts and optional build.max_variants_per_material check
int cmd_build_variants(std::span<const std::string_view> args) {
    std::string path;
    bool json = false;
    for (const std::string_view a : args) {
        if (a == "--json") json = true;
        else if (!a.starts_with("--") && path.empty()) path = std::string(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (path.empty()) { std::printf("usage: jage build variants <project> [--json]\n"); return 2; }
    MaterialVariantReport rep;
    std::string error;
    const bool ok = inspect_material_variants(path, rep, error, true);
    if (!ok && rep.materials.empty() && error.find("material variant limit exceeded") == std::string::npos) {
        if (json) std::printf("%s\n", core::json::write(Value(Object{{"ok", Value(false)}, {"error", Value(error)}})).c_str());
        else std::printf("%s\n", error.c_str());
        return 2;
    }
    if (json) {
        Array mats;
        for (const MaterialVariantCount& m : rep.materials) {
            Array keys;
            for (const std::string& k : m.keys) keys.emplace_back(k);
            mats.emplace_back(Object{{"material", Value(m.material)}, {"shader", Value(m.shader)}, {"variants", Value(m.variants)}, {"keys", Value(std::move(keys))}});
        }
        Array warnings;
        for (const std::string& w : rep.warnings) warnings.emplace_back(w);
        Object doc{{"max_variants_per_material", Value(rep.max_variants_per_material)}, {"total_variants", Value(rep.total_variants)}, {"within_limit", Value(ok)}, {"materials", Value(std::move(mats))}, {"warnings", Value(std::move(warnings))}};
        if (!ok) doc.emplace_back("error", Value(error));
        std::printf("%s\n", core::json::write(Value(std::move(doc))).c_str());
        return ok ? 0 : 1;
    }
    const std::string limit_text = rep.max_variants_per_material == 0 ? "no limit" : "limit " + std::to_string(rep.max_variants_per_material) + " per material";
    std::printf("material variants: %" PRIu64 " across %zu material%s (%s)\n",
                rep.total_variants, rep.materials.size(), rep.materials.size() == 1 ? "" : "s", limit_text.c_str());
    for (const MaterialVariantCount& m : rep.materials) {
        std::printf("  %s (%s): %" PRIu64 " variant%s\n", m.material.c_str(), m.shader.c_str(), m.variants, m.variants == 1 ? "" : "s");
    }
    for (const std::string& w : rep.warnings) std::printf("  warning: %s\n", w.c_str());
    if (!ok) std::printf("error: %s\n", error.c_str());
    return ok ? 0 : 1;
}

int cmd_build(std::span<const std::string_view> args) {
    if (args.size() == 1 && args.front() == "--trust-extensions") {
        std::string worker;
        if (platform::get_env("JAGE_BAKE_WORKER", worker) && worker == "1") return detail::bake_worker();
    }
    if (!args.empty() && args[0] == "info" && std::find(args.begin(), args.end(), "--platform") == args.end()) return cmd_build_info(args.subspan(1));
    if (!args.empty() && args[0] == "variants" && std::find(args.begin(), args.end(), "--platform") == args.end()) return cmd_build_variants(args.subspan(1));
    // a platform's plug-in from its installed export package registers its options before they are read; an unknown platform is said before them
    for (std::size_t i = 0; i + 1 < args.size(); ++i)
        if (std::string error; args[i] == "--platform" && exporter_for(args[i + 1], error) == nullptr) { std::printf("build failed: %s\n", error.c_str()); return 1; }
    BuildOptions o;
    // the seed and the pack keys are zeroed on every way out of the command
    struct Secrets {
        BuildOptions& options;
        ~Secrets() {
            platform::wipe(options.signing_key);
            for (auto& entry : options.pack_keys) platform::secure_zero(entry.second.data(), entry.second.size());
        }
    } const secrets{o};
    std::string& base = o.base;
    Store store;
    bool store_named = false;
    bool json = false, load_player = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--platform" && v) o.platform = std::string(args[++i]);
        else if (a == "--allow-package-steps" && v) o.allow_package_steps.emplace_back(args[++i]);
        else if (a == "--storefront" && v) o.storefront = std::string(args[++i]);
        else if (a == "--out" && v) o.out = platform::absolute_path(args[++i]);
        else if (a == "--profile" && v) o.profile = std::string(args[++i]);
        else if (a == "--textures-by-path" && v) o.textures_by_path = std::string(args[++i]);
        else if (a == "--runtime" && v) o.runtimes.push_back(platform::absolute_path(args[++i]));
        else if (a == "--assembly" && v) o.assemblies.push_back(platform::absolute_path(args[++i]));
        else if (a == "--library" && v) o.libraries.push_back(platform::absolute_path(args[++i]));
        else if (a == "--module" && v) o.modules.push_back(platform::absolute_path(args[++i]));
        else if (a == "--census-module" && v) o.census_modules.push_back(platform::absolute_path(args[++i]));
        else if (a == "--signing-key" && v) {
            if (std::string error; !platform::read_secret("--signing-key", o.key_sources.emplace_back(args[++i]), o.signing_key, error)) { std::printf("%s\n", error.c_str()); return 2; }
        }
        else if (a == "--release") o.release = true;
        else if (a == "--development") o.development = true;
        else if (a == "--server") o.server = true;
        else if (a == "--coreclr") o.coreclr = true;
        else if (a == "--shaders-only") o.shaders_only = true;
        else if (a == "--load-player") load_player = true;
        else if (a == "--device-table" && v) o.device_table = args[++i];
        else if (a == "--trust-extensions") o.trust_extensions = !core::mcp_call();
        else if (a == "--verify-bake") o.verify_bake = true;
        else if (a == "--clean") o.clean = true;
        else if (a == "--symbols" && v) o.symbols = platform::absolute_path(args[++i]);
        else if (a == "--code-base" && v) o.code_base = platform::absolute_path(args[++i]);
        else if (a == "--lock-wait" && v) {
            std::uint64_t seconds = 0;
            if (!number(args[++i], seconds) || seconds > 86400) { std::printf("--lock-wait takes seconds, 0 to 86400\n"); return 2; }
            o.native_lock_wait_ms = static_cast<std::int64_t>(seconds) * 1000;
        }
        else if (a == "--sequence" && v) { if (!number(args[++i], o.sequence)) { std::printf("--sequence takes the release number\n"); return 2; } }
        else if (a == "--revision" && v) o.source_revision = std::string(args[++i]);
        else if (a == "--reblock") o.reblock = true;
        else if (a == "--base" && v) base = platform::absolute_path(args[++i]);
        else if (a == "--store" && v) { if (!parse_store(args[++i], store)) { std::printf("--store is steam, a patch limit in bytes or a port's store from JAGE_PLATFORM_DATA\n"); return 2; } store_named = true; }
        else if (a == "--pack-key" && v) {
            const std::string_view kv = args[++i];
            const std::size_t eq = kv.find('=');
            if (eq == std::string_view::npos || eq == 0) { std::printf("--pack-key takes <pack>=env:<VARIABLE> or <pack>=file:<path>\n"); return 2; }
            // the pack's name is not shown either: a key with '=' in it splits there
            std::string hex, error;
            PackKey key{};
            const platform::WipeOnExit wipe_hex(hex), wipe_key(key.data(), key.size());
            if (!platform::read_secret("--pack-key", o.key_sources.emplace_back(kv.substr(eq + 1)), hex, error)) { std::printf("%s\n", error.c_str()); return 2; }
            if (!parse_key(hex, key)) { std::printf("--pack-key: the key is 64 hex digits\n"); return 2; }
            o.pack_keys[std::string(kv.substr(0, eq))] = key;
        }
        else if (a == "--json") json = true;
        else if (a == "--progress") continue;
        else if (a == "--") {
            // the rest is the app's command line, for the exporter's --launch
            for (++i; i < args.size(); ++i) o.run_arguments.emplace_back(args[i]);
            break;
        }
        else if (a.starts_with("--") && a.find('=') != std::string_view::npos) {
            // --name=<value>: no option takes this form, and the value after '=' may be a secret, so it is never shown
            const std::string_view name = a.substr(0, a.find('='));
            std::string_view refused;
            (void)exporter_option(name, refused);
            if (name == "--signing-key" || name == "--pack-key")
                std::printf("%.*s takes its source as the next argument: %.*s %senv:<VARIABLE> or %.*s %sfile:<path>\n", static_cast<int>(name.size()), name.data(), static_cast<int>(name.size()), name.data(),
                            name == "--pack-key" ? "<pack>=" : "", static_cast<int>(name.size()), name.data(), name == "--pack-key" ? "<pack>=" : "");
            else if (!refused.empty())
                std::printf("%.*s: %.*s\n", static_cast<int>(name.size()), name.data(), static_cast<int>(refused.size()), refused.data());
            else
                std::printf("unknown argument %s: options take their value as the next argument\n", platform::shown_argument(a).c_str());
            return 2;
        }
        else if (std::string_view refused; const ExporterOption* eo = exporter_option(a, refused)) {
            if (eo->value.empty()) { o.exporter_options.emplace_back(std::string(eo->name), "on"); continue; }
            if (!v) { std::printf("--%.*s takes <%.*s>\n", static_cast<int>(eo->name.size()), eo->name.data(), static_cast<int>(eo->value.size()), eo->value.data()); return 2; }
            if (eo->name == "device" && args[i + 1].empty()) { std::printf("%.*s\n", static_cast<int>(kEmptyDevice.size()), kEmptyDevice.data()); return 2; }
            o.exporter_options.emplace_back(std::string(eo->name), std::string(args[++i]));
        }
        else if (!refused.empty()) {
            // the value after it is a secret: it is neither read nor printed
            std::printf("%.*s: %.*s\n", static_cast<int>(a.size()), a.data(), static_cast<int>(refused.size()), refused.data());
            return 2;
        }
        else if (!a.starts_with("--") && o.project.empty()) o.project = platform::absolute_path(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    const auto given = [&](std::string_view name) { return std::ranges::any_of(o.exporter_options, [&](const auto& x) { return x.first == name && !x.second.empty(); }); };
    if (o.release && o.platform == "android" && given("bundle") && !given("keystore")) {
        std::printf("%.*s\n", static_cast<int>(android::kReleaseBundleKey.size()), android::kReleaseBundleKey.data());
        return 2;
    }
    // the seal's options of a macOS client are usage errors, said before anything is read; a server's are refused by the exporter
    if (o.platform == "macos" && !o.server) {
        const auto option = [&](std::string_view name) {
            std::string value;
            for (const auto& [k, x] : o.exporter_options) if (k == name) value = x;
            return value;
        };
        macos::SealOptions seal;
        if (std::string error; !macos::read_seal_options(option("sign-identity"), !option("notarize").empty(), option("notary-profile"), option("entitlements"), seal, error, option("notary-keychain"))) {
            std::printf("%s\n", error.c_str());
            return 2;
        }
    }
    // --progress: the records of an operation (manual 02, "Progress records"), the build's stages as steps and the launched app's lines as output
    std::size_t until_dash = 0;
    while (until_dash < args.size() && args[until_dash] != "--") ++until_dash;
    if (o.shaders_only && (!o.out.empty() || o.release || o.server || !base.empty() || !o.run_arguments.empty())) {
        std::printf("--shaders-only makes no game, because no driver checked its pipelines: it takes no --out, --release, --server, --base and no arguments of an app\n");
        return 2;
    }
    core::Progress progress(core::Progress::progress_requested(args.first(until_dash)));
    if (o.reblock && base.empty()) { std::printf("--reblock needs --base <build|index> for the download estimate\n"); return 2; }
    if (o.project.empty() || o.platform.empty() || (o.out.empty() && !o.shaders_only) || (progress.on() && !base.empty() && base == o.out)) {
        if (progress.on() && !base.empty()) std::printf("--progress takes no --base equal to --out\n");
        std::string missing;
        for (const auto& [empty, what] : {std::pair{o.project.empty(), "the project folder (. for this one)"}, std::pair{o.platform.empty(), "--platform <name>"}, std::pair{o.out.empty() && !o.shaders_only, "--out <folder>"}})
            if (empty) missing += (missing.empty() ? "" : ", ") + std::string(what);
        if (!missing.empty()) std::printf("jage build needs %s, for example: jage build . --platform %s --out builds/%s\n\n", missing.c_str(), std::string(host_platform()).c_str(), std::string(host_platform()).c_str());
        std::fputs(core::usage_text(*core::find_command("build")).c_str(), stdout);
        return 2;
    }
    {
        core::EnginePinCheck pin_check;
        std::string pin_error;
        scene::FileStepSnapshot after_save;
        if (!scene::begin_project_read(o.project, after_save, pin_error) || !platform::check_project_engine_pin(o.project, "build", o.release, pin_check, pin_error)) {
            if (progress.on()) return progress.refuse(pin_error);
            std::printf("%s\n", pin_error.c_str());
            return 1;
        }
    }
    std::uint64_t stages_ended = 0;
    std::optional<core::WorkRecords> records;
    std::optional<BuildTalk> talk;
    o.show_package_command = [](std::string_view line) {
        std::fprintf(stderr, "%.*s", static_cast<int>(line.size()), line.data());
        std::fflush(stderr);
    };
    if (!progress.on() && !json && platform::output_is_terminal() && platform::input_is_terminal()) {
        o.confirm_package = [](std::string_view identity) {
            std::fprintf(stderr, "Allow ALL run steps for %.*s in this project? [y/N] ", static_cast<int>(identity.size()), identity.data());
            std::fflush(stderr);
            char answer[16]{};
            if (std::fgets(answer, sizeof(answer), stdin) == nullptr) return false;
            const std::string_view reply(answer);
            return reply == "y\n" || reply == "Y\n" || reply == "yes\n";
        };
    }
    if (!progress.on() && !json && platform::output_is_terminal()) {
        talk.emplace(stdout);
        o.stage_ended = [&talk](std::string_view stage, double seconds) { talk->ended(stage, seconds); };
    }
    if (progress.on()) {
        o.stage_ended = [&progress, &stages_ended](std::string_view stage, double) { (void)progress.step(std::string(stage) + " done", ++stages_ended, 0); };
        records.emplace(progress);
        o.launch_echo = [&progress](std::string_view line, bool app) { (void)progress.output(line, app ? "device" : "build"); };
    }
    // the patch rules of the platform's store unless --store names others
    if (const Exporter* e = find_exporter(o.platform); e != nullptr && !store_named) store = e->default_store();
    BuildResult r;
    std::string error;
    ProgressRecords loading(progress);
    std::optional<PlayerLoad> load;
    if (load_player) load.emplace(progress.on() ? &loading : nullptr);
    const bool built = build_project(o, r, error);
    load.reset();
    talk.reset();
    records.reset();
    if (!built) {
        if (error.contains("run steps need approval")) error += ". Open a terminal and run " + line_with_device(args.first(until_dash), {});
        if (r.device.first) error += ": " + line_with_device(args, r.device.id);
        if (progress.on()) return progress.refuse("build failed: " + error, 1, first_device_json(r.device));
        std::printf("build failed: %s\n", error.c_str());
        return 1;
    }
    if (o.shaders_only) {
        Object out{{"project", Value(o.project)}, {"platform", Value(o.platform)}, {"shaders_only", Value(true)}, {"shaders", Value(static_cast<std::int64_t>(r.shaders))}, {"pipelines_listed", Value(static_cast<std::int64_t>(r.pipelines))}};
        if (progress.on()) return progress.succeed(Value(std::move(out)), 0);
        if (json) { std::printf("%s\n", core::json::write(Value(std::move(out))).c_str()); return 0; }
        std::printf("compiled %" PRIu64 " shaders of %s for %s into its build cache; %" PRIu64 " pipelines listed, none checked by a driver, and no game written\n", r.shaders, o.project.c_str(), o.platform.c_str(), r.pipelines);
        for (const std::string& line : r.report_lines) std::printf("%s\n", line.c_str());
        for (const std::string& w : r.warnings) std::printf("  warning: %s\n", w.c_str());
        return 0;
    }
    PatchReport patch;
    bool estimated = false;
    if (!base.empty()) {
        ChunkIndex a, b;
        estimated = index_builds(base, o.out, a, b, error) && estimate_patch(a, b, o.out, store, patch, error);
        if (!estimated) {
            r.warnings.push_back("patch estimate unavailable for " + base + ": " + error);
        } else {
            if (progress.on() && !patch.within_budget) r.warnings.push_back("patch over budget, download " + mib(patch.download));
            r.report.emplace_back("patch", patch.json());
            if (o.reblock) r.report_lines.push_back("  download with new blocks: " + mib(patch.download));
        }
    }
    std::uint64_t by_class[3] = {0, 0, 0};
    for (const BuildFile& f : r.files) by_class[f.cls == "runtime" ? 0 : f.cls == "code" ? 1 : 2] += f.size;
    // the exporter's --install and --launch: with --json their result is a member of the one document, the app's output on stderr
    const Exporter* launcher = find_exporter(o.platform);
    const bool launching = launcher != nullptr && launcher->launches(o);
    int launch_code = 0;
    std::string launch_error;
    Object launch_report;
    bool launched = true;
    if (launching && (json || progress.on())) launched = launcher->launch(o, r, true, launch_report, launch_code, launch_error);
    if (json || progress.on()) {
        Object out;
        out.emplace_back("build", Value(r.build_id));
        out.emplace_back("out", Value(o.out));
        out.emplace_back("platform", Value(o.platform));
        Object defaults;
        for (const auto& [k, v] : r.renderer_defaults) defaults.emplace_back(k, v);
        out.emplace_back("renderer", Value(Object{{"profile", Value(o.profile)}, {"family", Value(r.family)}, {"tier", Value(r.quality_tier)}, {"defaults", Value(std::move(defaults))}}));
        out.emplace_back("signing", Value(r.signing));
        out.emplace_back("release_key", Value(r.release_key));
        out.emplace_back("release_key_file", Value(r.release_key_file));
        out.emplace_back("development", Value(o.development));
        out.emplace_back("coreclr", Value(o.coreclr));
        out.emplace_back("runtime", Value(by_class[0]));
        out.emplace_back("code", Value(by_class[1]));
        out.emplace_back("content", Value(by_class[2]));
        out.emplace_back("layout", Value(r.layout_hash));
        out.emplace_back("game_library", Value(r.game_library));
        out.emplace_back("game_patch", Value(r.game_patch));
        if (!r.module_patches.empty()) {
            Array mps;
            for (const std::string& mp : r.module_patches) mps.emplace_back(mp);
            out.emplace_back("module_patches", Value(std::move(mps)));
        }
        out.emplace_back("symbols", Value(r.symbols));
        Array runtime_symbols;
        for (const std::string& f : r.runtime_symbols) runtime_symbols.emplace_back(f);
        out.emplace_back("runtime_symbols", Value(std::move(runtime_symbols)));
        out.emplace_back("native_cached", Value(r.native_cached));
        out.emplace_back("native_key", Value(r.native_key));
        Array native_inputs;
        for (const std::string& line : r.native_inputs) native_inputs.emplace_back(line);
        out.emplace_back("native_inputs", Value(std::move(native_inputs)));
        out.emplace_back("files_written", Value(r.files_written));
        out.emplace_back("files_kept", Value(r.files_kept));
        Array tier_pipelines;
        for (const TierPipelineCount& tp : r.tier_pipelines) {
            tier_pipelines.emplace_back(Object{{"tier", Value(tp.tier)}, {"pipelines", Value(tp.pipelines)}, {"bytes", Value(tp.bytes)}});
        }
        const platform::MemoryAllowance memory = platform::memory_allowance();
        Array mat_variants;
        for (const MaterialVariantCount& mv : r.material_variants) {
            mat_variants.emplace_back(Object{{"material", Value(mv.material)}, {"shader", Value(mv.shader)}, {"variants", Value(mv.variants)}});
        }
        Object shaders{{"entries", Value(r.shaders)}, {"pipelines", Value(r.pipelines)}, {"pipeline_list_bytes", Value(r.pipeline_list_bytes)}, {"max_pipelines_per_tier", Value(r.max_pipelines_per_tier)}, {"tier_pipelines", Value(std::move(tier_pipelines))}, {"max_variants_per_material", Value(r.max_variants_per_material)}, {"material_variants_total", Value(r.total_material_variants)}, {"material_variants", Value(std::move(mat_variants))}, {"census_runs", Value(r.census_runs)}, {"census_side_by_side", Value(r.census_players)}, {"check_side_by_side", Value(r.shader_check_players)}, {"memory_bytes", Value(memory.bytes())}, {"memory_limit", Value(memory.limited() ? "container" : "machine")}, {"cpus", Value(std::uint64_t{platform::usable_threads()})}, {"pipelines_from_engine", Value(r.pipelines_from_engine)}, {"checked", Value(r.shaders_checked)}, {"check_peak_resident_bytes", Value(r.shader_check_peak_bytes)}, {"census_longest_step_ms", Value(r.census_longest_step_ms)}, {"census_longest_step", Value(r.census_longest_step)}, {"check_longest_step_ms", Value(r.shader_check_longest_step_ms)}, {"check_longest_step", Value(r.shader_check_longest_step)}, {"draws", Value(r.player_draws)}, {"target", Value(r.shader_target)}};
        shaders.emplace_back("census_reused", Value(r.census_reused));
        shaders.emplace_back("census_builds", Value(Array(r.census_builds.begin(), r.census_builds.end())));
        shaders.emplace_back("census_minutes", Value(r.census_minutes));
        for (const auto& [k, value] : r.shader_report) shaders.emplace_back(k, value);
        out.emplace_back("shaders", Value(std::move(shaders)));
        Array shader_packs;
        for (const ShaderPackReport& sp : r.shader_packs)
            shader_packs.emplace_back(Object{{"pack", Value(sp.pack)}, {"target", Value(sp.target)}, {"limits", Value(sp.limits)}, {"entries", Value(sp.entries)}, {"pipelines", Value(sp.pipelines)}});
        out.emplace_back("shader_packs", Value(std::move(shader_packs)));
        out.emplace_back("layout_folder", Value(r.layout));
        out.emplace_back("app", Value(r.app));
        out.emplace_back("executable", Value(r.executable));
        out.emplace_back("app_signing", Value(r.app_signing));
        for (const auto& [k, value] : r.report) out.emplace_back(k, value);
        Array native;
        for (const build::NativeLibraryReport& n : r.native_libraries) native.emplace_back(Object{{"file", Value(n.file)}, {"key", Value(n.key)}, {"bytes", Value(n.bytes)}});
        out.emplace_back("native_libraries", Value(std::move(native)));
        Array package_steps;
        for (const PackageBuildStep& step : r.package_steps) {
            Array paths;
            for (const std::string& path : step.files) paths.emplace_back(path);
            package_steps.emplace_back(Object{{"package", Value(step.package)}, {"name", Value(step.name)}, {"kind", Value(step.kind)}, {"files", Value(std::move(paths))}});
        }
        out.emplace_back("package_steps", Value(std::move(package_steps)));
        Array data_credits;
        for (const DataCredit& dc : r.data_credits)
            data_credits.emplace_back(Object{{"world", Value(dc.world)}, {"credit", Value(dc.credit)}});
        out.emplace_back("data_credits", Value(std::move(data_credits)));
        out.emplace_back("notes", Value(Array(r.notes.begin(), r.notes.end())));
        out.emplace_back("extras", Value(Array(r.extras.begin(), r.extras.end())));
        out.emplace_back("removed", Value(Array(r.removed.begin(), r.removed.end())));
        Object stages;
        for (const BuildStage& st : r.stages) stages.emplace_back(st.name, Value(st.seconds));
        out.emplace_back("stages", Value(std::move(stages)));
        Array packs;
        for (const PackReport& p : r.packs) packs.emplace_back(Object{{"name", Value(p.name)}, {"file", Value(p.file)}, {"size", Value(p.size)}, {"packages", Value(p.packages)}, {"plain", Value(p.plain)}, {"padding", Value(p.padding)}, {"reused", Value(p.reused)}});
        out.emplace_back("packs", Value(std::move(packs)));
        Array warnings;
        for (const std::string& w : r.warnings) warnings.emplace_back(w);
        out.emplace_back("warnings", Value(std::move(warnings)));
        out.emplace_back("clips_derived", Value(static_cast<std::int64_t>(r.clips_derived)));
        Array model_sources;
        for (const BuildResult::ModelSource& m : r.model_sources) model_sources.emplace_back(Object{{"path", Value(m.path)}, {"reader", Value(m.reader)}, {"bytes", Value(m.bytes)}});
        out.emplace_back("model_sources", Value(std::move(model_sources)));
        if (!r.texture_profile.empty()) {
            core::json::Object t;
            t.emplace_back("profile", Value(r.texture_profile));
            t.emplace_back("material_textures", Value(static_cast<std::int64_t>(r.material_textures)));
            t.emplace_back("blobs", Value(static_cast<std::int64_t>(r.texture_blobs)));
            t.emplace_back("stripped", Value(static_cast<std::int64_t>(r.textures_stripped)));
            t.emplace_back("model_textures_derived", Value(static_cast<std::int64_t>(r.model_textures_derived)));
            t.emplace_back("model_textures_cached", Value(static_cast<std::int64_t>(r.model_textures_cached)));
            t.emplace_back("model_images_stripped_bytes", Value(static_cast<std::int64_t>(r.model_images_stripped_bytes)));
            t.emplace_back("terrain_textures_derived", Value(static_cast<std::int64_t>(r.terrain_textures_derived)));
            t.emplace_back("terrain_textures_cached", Value(static_cast<std::int64_t>(r.terrain_textures_cached)));
            t.emplace_back("by_path_blobs", Value(static_cast<std::int64_t>(r.by_path_blobs)));
            t.emplace_back("by_path_bytes", Value(static_cast<std::int64_t>(r.by_path_bytes)));
            if (!r.by_path_mode.empty()) t.emplace_back("by_path_mode", Value(r.by_path_mode));
            if (!r.by_path_finding.empty()) t.emplace_back("by_path_finding", Value(r.by_path_finding));
            t.emplace_back("by_path_save_bytes", Value(static_cast<std::int64_t>(r.by_path_save_bytes)));
            if (!r.by_path_textures.empty()) {
                Array bp_arr;
                for (const BuildResult::ByPathTextureReport& bp : r.by_path_textures) {
                    bp_arr.emplace_back(Object{
                        {"path", Value(bp.path)},
                        {"bytes", Value(static_cast<std::int64_t>(bp.bytes))},
                        {"shipped", Value(bp.shipped)},
                        {"material", Value(bp.material_forms)},
                        {"import", Value(bp.import_form)},
                        {"kept_by", Value(bp.kept_by)},
                    });
                }
                t.emplace_back("by_path_textures", Value(std::move(bp_arr)));
            }
            if (!r.texture_packs.empty()) {
                Array tex_packs;
                for (const TexturePackReport& tp : r.texture_packs)
                    tex_packs.emplace_back(Object{{"format", Value(tp.format)}, {"profile", Value(tp.profile)}, {"table", Value(tp.table)}, {"pack", Value(tp.pack)},
                                              {"blobs", Value(static_cast<std::int64_t>(tp.blobs))}, {"bytes", Value(static_cast<std::int64_t>(tp.bytes))}});
                t.emplace_back("packs", Value(std::move(tex_packs)));
            }
            out.emplace_back("textures", Value(std::move(t)));
        }
        if (!r.sprite_profile.empty())
            out.emplace_back("sprites", Value(Object{{"profile", Value(r.sprite_profile)}, {"atlases", Value(static_cast<std::int64_t>(r.sprite_atlases))}, {"layers", Value(static_cast<std::int64_t>(r.sprite_layers))},
                                                     {"sprites", Value(static_cast<std::int64_t>(r.sprites))}, {"member_sources_shipped", Value(static_cast<std::int64_t>(r.sprite_sources_shipped))}, {"bytes", Value(static_cast<std::int64_t>(r.sprite_bytes))}}));
        if (!r.impostors.empty()) {
            Array entries;
            for (const ImpostorReport& imp : r.impostors)
                entries.emplace_back(Object{{"name", Value(imp.name)}, {"atlas_size", Value(static_cast<std::int64_t>(imp.atlas_size))}, {"bytes", Value(static_cast<std::int64_t>(imp.bytes))}, {"cached", Value(imp.cached)}, {"captured", Value(imp.captured)}});
            out.emplace_back("impostors", Value(Object{{"count", Value(static_cast<std::int64_t>(r.impostors.size()))}, {"total_bytes", Value(static_cast<std::int64_t>(r.impostor_bytes))}, {"entries", Value(std::move(entries))}}));
        }
        if (launching) out.emplace_back("launch", Value(std::move(launch_report)));
        if (progress.on()) {
            if (launching && !launched) return progress.refuse("launch failed: " + launch_error);
            return progress.succeed(Value(std::move(out)), launching ? launch_code : 0);
        }
        std::printf("%s\n", core::json::write(Value(std::move(out))).c_str());
    } else {
        std::printf("built %s for %s%s into %s: build %s, runtime %s, code %s, content %s in %zu packs (%" PRIu64 " imports run, %" PRIu64 " meshes and %" PRIu64 " clips derived)\n", o.project.c_str(), o.platform.c_str(), o.development ? (o.coreclr ? " as a development build on CoreCLR" : " as a development build") : "", o.out.c_str(),
                    r.build_id.substr(0, 12).c_str(), mib(by_class[0]).c_str(), mib(by_class[1]).c_str(), mib(by_class[2]).c_str(), r.packs.size(), r.imports_run, r.meshes_derived, r.clips_derived);
        for (const PackReport& p : r.packs)
            std::printf("  pack %s: %s, %" PRIu64 " packages, %s plain, %s padding%s%s%s\n", p.file.c_str(), mib(p.size).c_str(), p.packages, mib(p.plain).c_str(), mib(p.padding).c_str(), p.encrypted ? ", encrypted" : "", p.mod_visible ? ", mod-visible" : "", p.reused ? ", unchanged" : "");
        for (const BuildResult::ModelSource& m : r.model_sources)
            std::printf("  model assets/%s ships its own file too, %s: %s\n", m.path.c_str(), mib(m.bytes).c_str(), m.reader.c_str());
        std::string defaults;
        for (const auto& [k, v] : r.renderer_defaults) {
            const std::string value = core::json::write_line(v);
            defaults += (defaults.empty() ? "" : ", ") + k + " " + value.substr(0, value.size() - 1);
        }
        if (!r.texture_profile.empty()) {
            std::printf("  textures: profile %s, %" PRIu64 " material textures in %" PRIu64 " blobs, %" PRIu64 " shipped without their source; %" PRIu64 " blobs only a load by path reads, %s\n", r.texture_profile.c_str(), r.material_textures,
                        r.texture_blobs, r.textures_stripped, r.by_path_blobs, mib(r.by_path_bytes).c_str());
            if (!r.by_path_mode.empty())
                std::printf("  textures by path: %s (%s)\n", r.by_path_mode.c_str(), r.by_path_finding.c_str());
            std::vector<const BuildResult::ByPathTextureReport*> omitted;
            for (const BuildResult::ByPathTextureReport& bp : r.by_path_textures) {
                if (bp.shipped)
                    std::printf("    assets/%s: %s (material: %s; import: %s; kept by: %s)\n", bp.path.c_str(), mib(bp.bytes).c_str(), bp.material_forms.c_str(), bp.import_form.c_str(), bp.kept_by.c_str());
                else
                    omitted.push_back(&bp);
            }
            if (!omitted.empty()) {
                std::string names;
                for (const BuildResult::ByPathTextureReport* bp : omitted)
                    names += (names.empty() ? "" : ", ") + std::string("assets/") + bp->path;
                std::printf("  textures by path omitted (%zu): %s\n", omitted.size(), names.c_str());
            }
            if (r.by_path_save_bytes > 0)
                std::printf("  textures by path: setting build.textures_by_path to \"none\" would save %s\n", mib(r.by_path_save_bytes).c_str());
        }
        for (const TexturePackReport& tp : r.texture_packs)
            std::printf("  texture pack %s: %s, profile %s, %" PRIu64 " blobs, %s, table %s\n", tp.pack.c_str(), tp.format.c_str(), tp.profile.c_str(), tp.blobs, mib(tp.bytes).c_str(), tp.table.c_str());
        if (!r.sprite_profile.empty())
            std::printf("  sprites: profile %s, %" PRIu64 " atlases in %" PRIu64 " layers, %" PRIu64 " sprites, %" PRIu64 " member sources shipped, %s\n", r.sprite_profile.c_str(), r.sprite_atlases, r.sprite_layers, r.sprites,
                        r.sprite_sources_shipped, mib(r.sprite_bytes).c_str());
        if (!r.impostors.empty()) {
            std::printf("  impostors: %zu packed (%s total)\n", r.impostors.size(), mib(r.impostor_bytes).c_str());
            for (const ImpostorReport& imp : r.impostors)
                std::printf("    %s: %u x %u atlas, %s (%" PRIu64 " bytes)%s\n", imp.name.c_str(), imp.atlas_size, imp.atlas_size, mib(imp.bytes).c_str(), imp.bytes, imp.captured ? " (captured)" : imp.cached ? " (cached)" : "");
        }
        std::printf("  renderer: profile %s, %s family, tier %s%s%s\n", o.profile.c_str(), r.family.c_str(), r.quality_tier.c_str(), defaults.empty() ? ", no engine defaults" : "; the tier's keys the project leaves unset: ", defaults.c_str());
        if (!r.player_draws) std::printf("  shaders: none, this platform's player draws nothing and its build has no shader pack\n");
        if (r.shaders != 0 && !r.shader_target.empty()) std::printf("  shaders: %" PRIu64 " precompiled for %s%s; the device's player answers every request from the pack, no player of this machine can play the build\n", r.shaders, r.shader_target.c_str(), r.census_runs != 0 ? (" from " + std::to_string(r.census_runs) + " census runs on this machine's device").c_str() : " from the previous build's census (its inputs unchanged)");
        else if (r.shaders != 0) std::printf("  shaders: %" PRIu64 " precompiled%s\n", r.shaders, r.census_runs != 0 ? (", from " + std::to_string(r.census_runs) + " census runs; the built player played each again and asked its pack for the whole census without a miss").c_str() : ", the previous build's census (its inputs unchanged, its check stands)");
        if (r.census_runs != 0 || r.census_reused != 0) {
            std::printf("  shader runs: %" PRIu64 " played, %" PRIu64 " reused, %.2f minutes", r.census_runs, r.census_reused, r.census_minutes);
            for (const std::string& id : r.census_builds) std::printf(", from build %s", id.c_str());
            std::printf("\n");
        }
        if (!r.census_sets.empty()) std::printf("  census sets: %s\n", r.census_sets.c_str());
        if (r.shader_packs.size() > 1)
            for (const ShaderPackReport& sp : r.shader_packs)
                std::printf("  shader pack %s: %" PRIu64 " entries for %s, %" PRIu64 " pipelines within %s\n", sp.pack.c_str(), sp.entries, sp.target.c_str(), sp.pipelines, sp.limits.c_str());
        if (r.census_players != 0)
            std::printf("  side by side: %" PRIu64 " census run%s%s at a time after the first; this build may use %s\n", r.census_players, r.census_players == 1 ? "" : "s",
                        r.shader_check_players != 0 ? (" and " + std::to_string(r.shader_check_players) + " of the check").c_str() : "", detail::allowance_text(platform::memory_allowance(), platform::cpu_allowance()).c_str());
        if (r.pipelines_from_engine != 0) std::printf("  pipelines: %" PRIu64 " of the census's graphics pipelines come proven with the engine, the driver made none of them again\n", r.pipelines_from_engine);
        if (r.shaders_checked) std::printf("  shader check: the built player's peak resident memory %s over its %" PRIu64 " runs\n", mib(r.shader_check_peak_bytes).c_str(), r.census_runs);
        if (r.pipelines != 0) {
            std::string tiers;
            for (const TierPipelineCount& tp : r.tier_pipelines) tiers += (tiers.empty() ? "" : ", ") + tp.tier + "=" + std::to_string(tp.pipelines);
            std::printf("  pipelines: %" PRIu64 " listed (%" PRIu64 " B%s%s, ceiling %" PRIu64 "), the census runs' own, of which a start of the game makes its tier's\n",
                        r.pipelines, r.pipeline_list_bytes, tiers.empty() ? "" : "; per tier: ", tiers.c_str(), r.max_pipelines_per_tier);
        }
        if (!r.material_variants.empty()) {
            std::string mats;
            for (const MaterialVariantCount& mv : r.material_variants) mats += (mats.empty() ? "" : ", ") + mv.material + "=" + std::to_string(mv.variants);
            const std::string limit_text = r.max_variants_per_material == 0 ? "no limit" : "limit " + std::to_string(r.max_variants_per_material) + " per material";
            std::printf("  material variants: %" PRIu64 " across %zu material%s (%s): %s\n",
                        r.total_material_variants, r.material_variants.size(), r.material_variants.size() == 1 ? "" : "s", limit_text.c_str(), mats.c_str());
        }
        if (!r.game_library.empty())
            std::printf("  game library %s%s%s%s, key %s, symbols %s\n", r.game_library.c_str(), r.native_cached ? " (unchanged, from the NativeAOT cache)" : "", r.game_patch.empty() ? "" : " with the binary diff ", r.game_patch.c_str(),
                        r.native_key.empty() ? "none" : r.native_key.c_str(), r.symbols.c_str());
        for (const std::string& mp : r.module_patches) std::printf("  module binary diff %s\n", mp.c_str());
        for (const std::string& f : r.runtime_symbols) std::printf("  player symbols %s\n", f.c_str());
        for (const std::string& line : r.report_lines) std::printf("%s\n", line.c_str());
        for (const build::NativeLibraryReport& n : r.native_libraries) std::printf("  %s\n", build::native_library_line(n).c_str());
        for (const DataCredit& dc : r.data_credits) std::printf("  data credit (%s): %s\n", dc.world.c_str(), dc.credit.c_str());
        for (const std::string& n : r.notes) std::printf("  note: %s\n", n.c_str());
        if (!r.extras.empty()) std::printf("  %zu file%s of layout-extras copied into %s\n", r.extras.size(), r.extras.size() == 1 ? "" : "s", o.out.c_str());
        std::string stages;
        for (const BuildStage& st : r.stages) {
            stages += (stages.empty() ? "" : ", ") + st.name + " " + std::to_string(static_cast<long long>(st.seconds * 1000.0 + 0.5)) + " ms";
            // the step of a child that ran longest, without the separators of the line
            const auto longest = [&stages](std::int64_t ms, const std::string& step) {
                if (ms <= 0) return;
                std::string text = step;
                for (char& c : text) c = c == ',' || c == ';' ? ' ' : c;
                stages += " (longest step " + std::to_string(ms) + " ms at " + text + ")";
            };
            if (st.name == "census") longest(r.census_longest_step_ms, r.census_longest_step);
            if (st.name == "shader_check") longest(r.shader_check_longest_step_ms, r.shader_check_longest_step);
        }
        std::printf("  stages: %s; %" PRIu64 " files written, %" PRIu64 " left unchanged\n", stages.c_str(), r.files_written, r.files_kept);
        for (const std::string& w : r.warnings) std::printf("  warning: %s\n", w.c_str());
    }
    // without --json the app's output follows the report; the exit code is the app's either way
    if (launching && !json && !launcher->launch(o, r, false, launch_report, launch_code, launch_error)) launched = false;
    if (launching) {
        if (!launched) {
            if (!json) std::printf("launch failed: %s\n", launch_error.c_str());
            return 1;
        }
        return launch_code;
    }
    if (base.empty()) return 0;
    if (!estimated) return 2;
    if (json) return patch.within_budget ? 0 : 1;
    return print_patch_report(patch, false, {});
}

int cmd_patch(std::span<const std::string_view> args) {
    const std::string_view usage = "usage: jage patch estimate --base <build|index> (--new <build|index> | --changed-deriver <name>...) [--store steam|<bytes>|<port store>] [--expect-zero] [--engine-only | --code-only] [--max-bytes <bytes>] [--json]\n       jage patch index <build> --out <index.json> [--chunk <bytes>]\n       jage patch manifest <folder> --out <dir> [--sequence <n>]\n       jage patch publish <build|manifest dir> --origin <dir> [--content <folder>] [--trusted-key <hex>]\n       jage patch code-base <build> --base <shipped build> [--symbols <dir>]\n       jage patch runtime <build> --runtime <dir> [--out <dir>] [--symbols <dir>] [--signing-key env:<variable>|file:<path>] [--json]\n";
    if (args.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
    std::string base, next, path, out, origin, content, key, symbols, runtime_dir, signing_seed;
    const platform::WipeOnExit wipe_seed(signing_seed);
    std::vector<std::string> changed_derivers;
    std::uint64_t chunk = 0, sequence = 0;
    Store store = Store::steam();
    bool json = false;
    PatchGate gate;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--base" && v) base = platform::absolute_path(args[++i]);
        else if (a == "--new" && v) next = platform::absolute_path(args[++i]);
        else if (a == "--out" && v) out = platform::absolute_path(args[++i]);
        else if (a == "--origin" && v) origin = platform::absolute_path(args[++i]);
        else if (a == "--content" && v) content = platform::absolute_path(args[++i]);
        else if (a == "--trusted-key" && v) key = std::string(args[++i]);
        else if (a == "--symbols" && v) symbols = platform::absolute_path(args[++i]);
        else if (a == "--runtime" && v) runtime_dir = platform::absolute_path(args[++i]);
        else if (a == "--changed-deriver" && v) changed_derivers.emplace_back(args[++i]);
        else if (a == "--signing-key" && v) {
            std::string error;
            if (!platform::read_secret("--signing-key", args[++i], signing_seed, error)) { std::printf("%s\n", error.c_str()); return 2; }
        }
        else if (a.starts_with("--signing-key=")) {
            std::printf("--signing-key takes its source as the next argument: --signing-key env:<VARIABLE> or --signing-key file:<path>\n");
            return 2;
        }
        else if (a == "--sequence" && v) { if (!number(args[++i], sequence)) { std::printf("--sequence takes the release number\n"); return 2; } }
        else if (a == "--chunk" && v) { if (!number(args[++i], chunk) || chunk == 0) { std::printf("--chunk takes bytes\n"); return 2; } }
        else if (a == "--max-bytes" && v) { if (!number(args[++i], gate.max_bytes) || gate.max_bytes == 0) { std::printf("--max-bytes takes bytes\n"); return 2; } }
        else if (a == "--store" && v) { if (!parse_store(args[++i], store)) { std::printf("--store is steam, a patch limit in bytes or a port's store from JAGE_PLATFORM_DATA\n"); return 2; } }
        else if (a == "--json") json = true;
        else if (a == "--expect-zero") gate.expect_zero = true;
        else if (a == "--code-only") gate.code_only = true;
        else if (a == "--engine-only") gate.engine_only = true;
        else if (!a.starts_with("--") && path.empty()) path = platform::absolute_path(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (args[0] == "estimate") {
        if (base.empty() || (next.empty() && changed_derivers.empty()) || (!next.empty() && !changed_derivers.empty())) {
            std::printf("%.*s", static_cast<int>(usage.size()), usage.data());
            return 2;
        }
        if (!changed_derivers.empty()) {
            ChunkIndex a;
            std::string error;
            if (!index_build(base, 0, a, error)) { std::printf("%s\n", error.c_str()); return 2; }
            PatchReport r;
            if (!predict_derivation_delta(a, changed_derivers, store, r, error)) { std::printf("%s\n", error.c_str()); return 2; }
            return print_patch_report(r, json, gate);
        }
        return estimate_and_print(base, next, store, json, gate);
    }
    if (args[0] == "index") {
        if (path.empty() || out.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
        ChunkIndex index;
        std::string error;
        if (!index_build(path, chunk, index, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (!platform::write_text(out, core::json::write(index_json(index)) + "\n")) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        std::printf("indexed %zu files of build %s in %" PRIu64 "-byte chunks into %s\n", index.files.size(), index.build_id.substr(0, 12).c_str(), index.chunk, out.c_str());
        return 0;
    }
    if (args[0] == "manifest") {
        if (path.empty() || out.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
        std::string seed, error;
        (void)platform::get_env("JAGE_BUILD_SIGNING_KEY", seed);
        if (!write_folder_manifest(path, out, seed, sequence, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("wrote the signed manifest of %s, release %" PRIu64 ", into %s\n", path.c_str(), sequence, out.c_str());
        return 0;
    }
    if (args[0] == "code-base") {
        // the shipped build's library stays, this build's ships as a binary diff; signed again with the key that signed the build
        if (path.empty() || base.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
        SigningKey signing = SigningKey::development();
        const platform::WipeOnExit wipe_signing(signing.seed.data(), signing.seed.size());
        std::string text, error, before, after;
        if (!signing_key_for(key_of_build(path), signing, error)) { std::printf("%s\n", error.c_str()); return 2; }
        Value m;
        core::json::ParseError perr;
        if (platform::read_text(platform::join(layout_directory(path), "manifest.json"), text) && core::json::parse(text, m, perr) && m.find("identity") != nullptr) before = m.find("identity")->find("build")->as_string();
        if (!rebase_game_code(path, base, signing, after, error)) { std::printf("%s\n", error.c_str()); return 1; }
        // the symbols follow the build id
        if (!symbols.empty() && before != after && platform::exists(platform::join(symbols, before)) && !platform::rename(platform::join(symbols, before), platform::join(symbols, after))) { std::printf("cannot move the symbols of %s\n", before.c_str()); return 1; }
        std::printf("rebased %s on %s: build %s\n", path.c_str(), base.c_str(), after.c_str());
        return 0;
    }
    if (args[0] == "runtime") {
        if (path.empty() || runtime_dir.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
        SigningKey signing = SigningKey::development();
        const platform::WipeOnExit wipe_signing(signing.seed.data(), signing.seed.size());
        std::string error;
        if (!signing_seed.empty()) {
            if (!SigningKey::from_hex(signing_seed, signing)) { std::printf("the signing key is 64 hex digits (an Ed25519 seed)\n"); return 2; }
        } else if (!signing_key_for(key_of_build(path), signing, error)) {
            std::printf("%s\n", error.c_str());
            return 2;
        }
        RuntimeUpdateReport rep;
        if (!update_build_runtime(path, runtime_dir, out, signing, rep, error, false, symbols)) { std::printf("%s\n", error.c_str()); return 1; }
        if (json) {
            std::printf("%s\n", core::json::write(rep.json()).c_str());
        } else {
            std::printf("updated runtime of %s (%s -> %s): build %s (%" PRIu64 " runtime files, %s changed)\n",
                        (out.empty() ? path : out).c_str(), rep.before_engine.c_str(), rep.after_engine.c_str(),
                        rep.after_build.substr(0, 12).c_str(), rep.runtime_files, mib(rep.changed_bytes).c_str());
            if (!rep.symbols.empty()) std::printf("  symbols %s\n", rep.symbols.c_str());
        }
        return 0;
    }
    if (args[0] == "publish") {
        if (path.empty() || origin.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
        PublishReport r;
        std::string error;
        if (!publish_origin(path, content.empty() ? path : content, key.empty() ? key_of_build(path) : key, origin, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("published build %s to %s: %" PRIu64 " packages, %" PRIu64 " new (%" PRIu64 " bytes)\n", r.build.substr(0, 12).c_str(), origin.c_str(), r.packages, r.written, r.bytes_written);
        return 0;
    }
    std::printf("%.*s", static_cast<int>(usage.size()), usage.data());
    return 2;
}

int cmd_packs(std::span<const std::string_view> args) {
    if (args.size() < 2 || args[0] != "validate") { std::printf("usage: jage packs validate <project> [--platform <name>]... [--development] [--json]\n"); return 2; }
    std::string project;
    std::vector<std::string> platforms;
    bool json = false, development = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--platform" && i + 1 < args.size()) platforms.emplace_back(args[++i]);
        else if (args[i] == "--development") development = true;
        else if (args[i] == "--json") json = true;
        else if (!args[i].starts_with("--") && project.empty()) project = platform::absolute_path(args[i]);
        else { std::printf("unknown argument %s\n", platform::shown_argument(args[i]).c_str()); return 2; }
    }
    // by default the desktop platforms
    if (platforms.empty())
        for (const Exporter* e : exporters()) if (e->family() == "desktop") platforms.emplace_back(e->name());
    std::vector<PackItem> items;
    DerivedSources derived;
    std::vector<std::string> warnings, issues;
    std::string error;
    if (!collect_items(project, items, warnings, error, nullptr, &derived, development)) { std::printf("%s\n", error.c_str()); return 1; }
    PacksDocument doc;
    if (!load_packs(project, items, doc, issues)) { for (const std::string& i : issues) std::printf("packs.json: %s\n", i.c_str()); return 1; }
    bool ok = true;
    Array per_platform;
    for (const std::string& pl : platforms) {
        Assignment a = assign_packs(doc, items, pl, development);
        check_derived_packs(doc, items, derived, pl, a, development);
        ok = ok && a.issues.empty();
        Array packs;
        for (std::size_t p = 0; p < doc.packs.size(); ++p) {
            std::uint64_t count = 0, bytes = 0;
            for (std::size_t i = 0; i < items.size(); ++i) if (a.pack_of[i] == static_cast<int>(p)) { ++count; bytes += items[i].bytes; }
            const char* note = !doc.packs[p].ship ? " (not shipped)" : doc.packs[p].development ? (development ? " (development)" : " (development only)") : "";
            if (!json) std::printf("%s pack %s: %" PRIu64 " items, %s%s\n", pl.c_str(), doc.packs[p].name.c_str(), count, mib(bytes).c_str(), note);
            packs.emplace_back(Object{{"name", Value(doc.packs[p].name)}, {"items", Value(count)}, {"bytes", Value(bytes)}, {"ship", Value(doc.packs[p].ship)}, {"development", Value(doc.packs[p].development)}});
        }
        Array iss;
        for (const std::string& i : a.issues) { iss.emplace_back(i); if (!json) std::printf("%s: %s\n", pl.c_str(), i.c_str()); }
        if (!json) std::printf("%s layout %s: %s\n", pl.c_str(), a.layout_hash.c_str(), a.issues.empty() ? "valid" : "INVALID");
        per_platform.emplace_back(Object{{"platform", Value(pl)}, {"layout", Value(a.layout_hash)}, {"valid", Value(a.issues.empty())}, {"packs", Value(std::move(packs))}, {"issues", Value(std::move(iss))}});
    }
    if (json) std::printf("%s\n", core::json::write(Value(Object{{"from_file", Value(doc.from_file)}, {"items", Value(static_cast<std::uint64_t>(items.size()))}, {"platforms", Value(std::move(per_platform))}})).c_str());
    return ok ? 0 : 1;
}

int cmd_verify(std::span<const std::string_view> args) {
    std::string build, key;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--key" && i + 1 < args.size()) key = std::string(args[++i]);
        else if (args[i] == "--json") json = true;
        else if (!args[i].starts_with("--") && build.empty()) build = std::string(args[i]);
        else { std::printf("unknown argument %s\n", platform::shown_argument(args[i]).c_str()); return 2; }
    }
    if (build.empty()) { std::printf("usage: jage verify <build | package> [--key <hex>] [--json]\n"); return 2; }
    if (key.empty()) key = key_of_build(build);
    VerifyReport r;
    std::string error;
    // a package file an exporter reads as the device does (an APK), else a build folder
    const Exporter* package = nullptr;
    for (const Exporter* e : exporters()) if (package == nullptr && e->verifies(build)) package = e;
    if (!(package != nullptr ? package->verify(build, key, r, error) : verify_build(build, key, r, error))) { std::printf("%s\n", error.c_str()); return 1; }
    if (json) {
        Array mismatches;
        for (const std::string& m : r.mismatches) mismatches.emplace_back(m);
        std::printf("%s\n", core::json::write(Value(Object{{"build", Value(r.build)}, {"key", Value(key)}, {"files", Value(r.files)}, {"packs", Value(r.packs)}, {"chunks", Value(r.chunks)}, {"bytes", Value(r.bytes)},
                                                           {"intact", Value(r.mismatches.empty())}, {"mismatches", Value(std::move(mismatches))}})).c_str());
    } else {
        for (const std::string& m : r.mismatches) std::printf("%s\n", m.c_str());
        std::printf("build %s: %" PRIu64 " files (%s) and %" PRIu64 " chunks of %" PRIu64 " packs %s\n", r.build.substr(0, 12).c_str(), r.files, mib(r.bytes).c_str(), r.chunks, r.packs,
                    r.mismatches.empty() ? "match the signed manifest" : "checked, and the build does not match its manifest");
        if (key != SigningKey::development().public_hex()) std::printf("  signed with the release key %s\n", key.c_str());
    }
    return r.mismatches.empty() ? 0 : 1;
}

int cmd_release_epic(std::span<const std::string_view> args) {
    constexpr const char* usage = "usage: jage release epic --organization <id> --product <id> --artifact <id> --client <id> --build <dir> --launch <relative executable> --out <dir> [--cloud <dir>] [--args <text>]\n";
    std::string organization, product, artifact, client, build, launch, out, cloud, app_args;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (i + 1 == args.size()) { std::printf("%s", usage); return 2; }
        const std::string value(args[++i]);
        if (a == "--organization") organization = value;
        else if (a == "--product") product = value;
        else if (a == "--artifact") artifact = value;
        else if (a == "--client") client = value;
        else if (a == "--build") build = platform::absolute_path(value);
        else if (a == "--launch") launch = value;
        else if (a == "--out") out = platform::absolute_path(value);
        else if (a == "--cloud") cloud = platform::absolute_path(value);
        else if (a == "--args") app_args = value;
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (organization.empty() || product.empty() || artifact.empty() || client.empty() || build.empty() || launch.empty() || out.empty()) { std::printf("%s", usage); return 2; }
    std::string folded, path_error;
    if (!platform::fold_relative(launch, folded, path_error)) { std::printf("--launch must stay inside the build\n"); return 2; }
    std::string text;
    Value manifest;
    core::json::ParseError perr;
    if (!platform::read_text(platform::join(layout_directory(build), "manifest.json"), text) || !core::json::parse(text, manifest, perr) || manifest.find("identity") == nullptr) {
        std::printf("no build at %s\n", build.c_str()); return 1;
    }
    const Value* identity = manifest.find("identity");
    const Value* storefront = identity->find("storefront"), *version = identity->find("version"), *id = identity->find("build");
    if (storefront == nullptr || storefront->type() != core::json::Type::String || storefront->as_string() != "epic" || version == nullptr || id == nullptr ||
        version->type() != core::json::Type::String || id->type() != core::json::Type::String || id->as_string().size() < 12) {
        std::printf("the build is not an Epic storefront layout\n"); return 1;
    }
    if (cloud.empty()) cloud = platform::join(out, "cloud");
    const auto quote = [](std::string_view value) {
        std::string result = "'";
        for (std::size_t i = 0; i < value.size(); ++i) {
            const auto mark = value.substr(i, 3);
            if (mark == "\xe2\x80\x98" || mark == "\xe2\x80\x99") { result += mark; result += mark; i += 2; }
            else { result += value[i]; if (value[i] == '\'') result += '\''; }
        }
        return result + "'";
    };
    const std::string build_version = version->as_string() + "+" + id->as_string().substr(0, 12);
    const std::string script = "param([Parameter(Mandatory=$true)][string]$BuildPatchTool)\n"
        "if (-not $env:EPIC_BPT_CLIENT_SECRET) { throw 'EPIC_BPT_CLIENT_SECRET is required' }\n"
        "& $BuildPatchTool " + quote("-OrganizationId=" + organization) + " " + quote("-ProductId=" + product) + " " + quote("-ArtifactId=" + artifact) + " " +
        quote("-ClientId=" + client) + " '-ClientSecretEnvVar=EPIC_BPT_CLIENT_SECRET' '-mode=UploadBinary' " + quote("-BuildRoot=" + build) + " " + quote("-CloudDir=" + cloud) + " " +
        quote("-BuildVersion=" + build_version) + " " + quote("-AppLaunch=" + launch) + " " + quote("-AppArgs=" + app_args) + "\n"
        "if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }\n";
    const std::string file = platform::join(out, "upload_epic.ps1");
    if (!platform::create_directories(out) || !platform::write_text(file, script)) { std::printf("cannot write %s\n", file.c_str()); return 1; }
    std::printf("wrote %s (upload runs only when this script is invoked)\n", file.c_str());
    return 0;
}

int cmd_release(std::span<const std::string_view> args) {
    const char* usage =
        "usage: jage release steam --app <id> --depot <platform>=<depot id>=<build dir>... --out <dir> "
        "[--tag <tag> --revision <sha> [--tag-revision <sha>] [--engine-revision <sha>] [--release-key <hex>] [--profile <name>] --scene-report <platform>[=<profile>]=<file>... [--framework-enabled] [--framework-checklist <file>]] "
        "[--branch <beta branch>] [--output <steamcmd output dir>] [--upload] [--json]\n"
        "       jage release verify --tag <tag> --revision <sha> [--tag-revision <sha>] [--engine-revision <sha>] [--release-key <hex>] [--profile <name>] "
        "--depot <platform>=<depot id>=<build dir>... --scene-report <platform>[=<profile>]=<file>... [--framework-enabled] [--framework-checklist <file>] [--out <file>] [--json]\n"
        "       jage release epic --organization <id> --product <id> --artifact <id> --client <id> --build <dir> --launch <relative executable> --out <dir> [--cloud <dir>] [--args <text>]\n";
    if (!args.empty() && args[0] == "epic") return cmd_release_epic(args);
    if (args.empty() || (args[0] != "steam" && args[0] != "verify")) { std::printf("%s", usage); return 2; }
    const bool verify_only = args[0] == "verify";
    SteamAppBuild b;
    ReleaseGateInput gate;
    std::string out;
    bool json = false;
    bool gate_requested = verify_only;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (!verify_only && a == "--app" && v) b.app_id = std::string(args[++i]);
        else if (!verify_only && a == "--branch" && v) b.branch = std::string(args[++i]);
        else if (a == "--out" && v) out = platform::absolute_path(args[++i]);
        else if (!verify_only && a == "--output" && v) b.build_output = platform::absolute_path(args[++i]);
        else if (!verify_only && a == "--upload") { b.preview = false; gate_requested = true; }
        else if (a == "--tag" && v) { gate.tag = std::string(args[++i]); gate_requested = true; }
        else if (a == "--revision" && v) { gate.revision = std::string(args[++i]); gate_requested = true; }
        else if (a == "--tag-revision" && v) { gate.tag_resolved_revision = std::string(args[++i]); gate_requested = true; }
        else if (a == "--engine-revision" && v) { gate.engine_revision = std::string(args[++i]); gate_requested = true; }
        else if (a == "--release-key" && v) { gate.release_key = std::string(args[++i]); gate_requested = true; }
        else if (a == "--profile" && v) { gate.expected_profile = std::string(args[++i]); gate_requested = true; }
        else if (a == "--framework-enabled") { gate.framework_enabled = true; gate_requested = true; }
        else if (a == "--framework-checklist" && v) { gate.framework_checklist_report = platform::absolute_path(args[++i]); gate.framework_enabled = true; gate_requested = true; }
        else if (a == "--json") json = true;
        else if (a == "--depot" && v) {
            const std::string s(args[++i]);
            const std::size_t e1 = s.find('='), e2 = e1 == std::string::npos ? std::string::npos : s.find('=', e1 + 1);
            if (e2 == std::string::npos) { std::printf("--depot takes <platform>=<depot id>=<build dir>\n"); return 2; }
            b.depots.push_back(SteamDepot{s.substr(0, e1), s.substr(e1 + 1, e2 - e1 - 1), platform::absolute_path(s.substr(e2 + 1)), {}});
        } else if (a == "--scene-report" && v) {
            const std::string s(args[++i]);
            const std::size_t e1 = s.find('=');
            if (e1 == std::string::npos) { std::printf("--scene-report takes <platform>[=<profile>]=<file>\n"); return 2; }
            const std::size_t e2 = s.find('=', e1 + 1);
            ReleaseSceneEvidence ev;
            ev.platform = s.substr(0, e1);
            if (e2 == std::string::npos) {
                ev.report_path = platform::absolute_path(s.substr(e1 + 1));
            } else {
                ev.profile = s.substr(e1 + 1, e2 - e1 - 1);
                ev.report_path = platform::absolute_path(s.substr(e2 + 1));
            }
            gate.scene_reports.push_back(std::move(ev));
            gate_requested = true;
        } else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (b.depots.empty() || (!verify_only && (b.app_id.empty() || out.empty()))) { std::printf("%s", usage); return 2; }
    const auto number = [](std::string_view id) { return !id.empty() && std::all_of(id.begin(), id.end(), [](char c) { return c >= '0' && c <= '9'; }); };
    if (!verify_only && !number(b.app_id)) { std::printf("--app %s is no Steam app id (a decimal number)\n", b.app_id.c_str()); return 2; }
    for (const SteamDepot& d : b.depots) if (!number(d.depot_id)) { std::printf("--depot %s=%s is no Steam depot id (a decimal number)\n", d.platform.c_str(), d.depot_id.c_str()); return 2; }

    ReleaseGateReport gate_report;
    if (gate_requested) {
        if (gate.release_key.empty()) (void)platform::get_env("JAGE_RELEASE_PUBLIC_KEY", gate.release_key);
        gate.depots = b.depots;
        std::string gate_error;
        if (!validate_release_gate(gate, gate_report, gate_error)) {
            if (json) std::printf("%s\n", core::json::write(Value(Object{{"ok", Value(false)}, {"error", Value(gate_error)}})).c_str());
            else std::printf("release gate failed: %s\n", gate_error.c_str());
            return 1;
        }
        if (verify_only) {
            const Value summary = release_gate_json(gate_report);
            if (!out.empty()) {
                const std::string parent(platform::parent_path(out));
                if ((!parent.empty() && !platform::create_directories(parent)) || !platform::write_text(out, core::json::write(summary) + "\n")) {
                    std::printf("cannot write %s\n", out.c_str());
                    return 1;
                }
            }
            if (json) std::printf("%s\n", core::json::write(summary).c_str());
            else std::printf("release gate passed: tag %s (%s), %zu depots verified\n", gate_report.tag.c_str(), gate_report.revision.substr(0, 12).c_str(), gate_report.depots.size());
            return 0;
        }
    }

    // the description names every depot's build: product, version, optional tag/commit and build id, never a time
    for (const SteamDepot& d : b.depots) {
        std::string text;
        Value m;
        core::json::ParseError perr;
        if (!platform::read_text(platform::join(layout_directory(d.content_root), "manifest.json"), text) || !core::json::parse(text, m, perr)) { std::printf("no build at %s\n", d.content_root.c_str()); return 1; }
        const Value* id = m.find("identity");
        if (b.description.empty()) {
            b.description = id->find("product")->as_string() + " " + id->find("version")->as_string();
            if (gate_requested) b.description += " " + gate_report.tag + " (" + gate_report.revision.substr(0, 7) + ")";
        }
        b.description += " " + d.platform + " " + id->find("build")->as_string().substr(0, 12);
    }
    if (b.build_output.empty()) b.build_output = platform::join(platform::normalize(out), "output");
    if (!platform::create_directories(out)) { std::printf("cannot create %s\n", out.c_str()); return 1; }
    for (const auto& [name, text] : steam_scripts(b)) {
        if (!platform::write_text(platform::join(out, name), text)) { std::printf("cannot write %s\n", name.c_str()); return 1; }
        if (!json) std::printf("wrote %s\n", platform::join(out, name).c_str());
    }
    if (gate_requested) {
        const std::string gate_file = platform::join(out, "release-gate.json");
        if (!platform::write_text(gate_file, core::json::write(release_gate_json(gate_report)) + "\n")) {
            std::printf("cannot write %s\n", gate_file.c_str());
            return 1;
        }
        if (!json) std::printf("wrote %s\n", gate_file.c_str());
    }
    if (json) {
        Object out_obj{
            {"ok", Value(true)},
            {"app_id", Value(b.app_id)},
            {"preview", Value(b.preview)},
            {"app_vdf", Value(platform::join(out, "app_build_" + b.app_id + ".vdf"))},
        };
        if (gate_requested) out_obj.emplace_back("gate", release_gate_json(gate_report));
        std::printf("%s\n", core::json::write(Value(std::move(out_obj))).c_str());
    } else {
        std::printf("%s: steamcmd +login <builder> +run_app_build %s +quit\n", b.preview ? "preview (nothing is uploaded)" : "UPLOAD", platform::join(out, "app_build_" + b.app_id + ".vdf").c_str());
    }
    return 0;
}

// jage seal: a finished macOS bundle signed with an identity, notarised and stapled on the Mac that holds the certificate.
int cmd_seal(std::span<const std::string_view> args) {
    constexpr std::string_view usage = "usage: jage seal <bundle> --sign-identity <name|sha-1|dry-run> [--notarize [--notary-profile <keychain item>] [--notary-keychain <keychain file>]] [--entitlements <plist>] [--json]\n";
    std::string bundle, identity, profile, keychain, entitlements;
    bool notarize = false, json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool v = i + 1 < args.size();
        if (a == "--sign-identity" && v) identity = std::string(args[++i]);
        else if (a == "--notary-profile" && v) profile = std::string(args[++i]);
        else if (a == "--notary-keychain" && v) keychain = platform::absolute_path(args[++i]);
        else if (a == "--entitlements" && v) entitlements = platform::absolute_path(args[++i]);
        else if (a == "--notarize") notarize = true;
        else if (a == "--json") json = true;
        else if (!a.starts_with("--") && bundle.empty()) bundle = platform::absolute_path(a);
        else { std::printf("unknown argument %s\n", platform::shown_argument(a).c_str()); return 2; }
    }
    if (bundle.empty()) { std::printf("%.*s", static_cast<int>(usage.size()), usage.data()); return 2; }
    macos::SealOptions options;
    std::string error;
    if (!macos::read_seal_options(identity, notarize, profile, entitlements, options, error, keychain)) { std::printf("%s\n", error.c_str()); return 2; }
    macos::SealReport r;
    if (!macos::seal_finished_bundle(bundle, options, r, error)) {
        if (json) std::printf("%s\n", core::json::write(Value(Object{{"bundle", Value(bundle)}, {"error", Value(error)}})).c_str());
        else std::printf("seal failed: %s\n", error.c_str());
        return 1;
    }
    if (json) {
        Object out{{"bundle", Value(bundle)}};
        for (auto& [k, value] : macos::seal_json(r)) out.emplace_back(k, std::move(value));
        std::printf("%s\n", core::json::write(Value(std::move(out))).c_str());
        return 0;
    }
    std::printf("sealed %s: %s, %zu nested Mach-O files first%s%s%s\n", bundle.c_str(), r.app_signing == "dry-run" ? "a dry run (hardened runtime, ad hoc)" : ("signed by " + r.signer).c_str(), r.nested.size(),
                r.notarized ? ", notarised" : "", r.stapled ? ", stapled" : "", r.gatekeeper ? ", Gatekeeper accepts it" : "");
    for (const macos::SealStage& st : r.stages) std::printf("  %s %.1f s\n", st.name.c_str(), st.seconds);
    for (const std::string& w : r.warnings) std::printf("  warning: %s\n", w.c_str());
    return 0;
}

// The probe: a project with a texture built against a stand-in runtime, its manifest verified, the texture read through the mount.
bool probe_build() {
    platform::ScopedTempDir dir_temp("build-probe");
    const std::string& dir = dir_temp.path();
    const std::string project = platform::join(dir, "project"), runtime = platform::join(dir, "runtime"), out = platform::join(dir, "out");
    std::string error;
    if (!scene::Project::create(project, "BuildProbe", error)) return false;
    assets::Image img;
    img.width = img.height = 4;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels.assign(64, 200);
    const std::vector<std::uint8_t> png = assets::encode_png(img);
    if (!platform::create_directories(platform::join(project, "assets/ui")) || !platform::write_file(platform::join(project, "assets/ui/probe.png"), png)) return false;
    if (!platform::write_text(platform::join(project, "assets/ui/probe.material.json"), R"({"format": "jage-material", "version": 2, "name": "Probe", "shader": "Lit"})")) return false;
    // the probe authors its project: the texture is listed, as jage assets scan lists it, before the build reads the manifest
    {
        assets::Database db(project);
        if (!db.open()) return false;
        db.scan();
        if (!db.save()) return false;
    }
    if (!platform::create_directories(runtime) || !platform::write_text(platform::join(runtime, "runtime.json"), "{\"platform\": \"" + host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") ||
        !platform::write_text(platform::join(runtime, "jage-player"), "stand-in")) return false;
    BuildOptions o;
    o.project = project;
    o.platform = host_platform();
    o.out = out;
    o.runtime = runtime;
    BuildResult r;
    bool ok = build_project(o, r, error);
    if (ok) {
        Content c;
        ok = c.open(out, trusted_manifest_key(out), error);
        if (ok) {
            const std::string root = platform::join(r.layout, "content");
            c.mount(root);
            std::vector<std::uint8_t> back;
            ok = platform::read_file(platform::join(root, "assets/ui/probe.png"), back) && back == png && platform::exists(platform::join(root, "project.json")) &&
                 r.max_variants_per_material == 0 && r.total_material_variants == 1 && r.material_variants.size() == 1 && r.material_variants[0].variants == 1;
        }
    }
    if (ok) {
        StorageSettings valid, invalid;
        valid.configured = invalid.configured = true;
        valid.max_writes_per_minute = 8;
        invalid.max_writes_per_minute = 40;
        StoragePolicy pol;
        pol.write_budget.max_writes_per_minute = 16;
        std::string check_err;
        ok = validate_storage_budget(host_platform(), valid, pol, check_err) && !validate_storage_budget(host_platform(), invalid, pol, check_err);
        if (!ok) error = "storage budget probe failed";
    }
    return ok;
}

}  // namespace
}  // namespace jage::build

JAGE_COMMAND_MORE("build", "build", "build a project into the player layout through its platform's exporter: content in packs, code and engine runtime in their own files, a signed manifest (--release: with the project's own release key, which its first release build makes), and the platform's packaging (a macOS bundle, sealed with a Developer ID, the hardened runtime and a notarisation with --sign-identity and --notarize, an Android APK with the device-owner command when player.android_kiosk is true, a screensaver beside a desktop game with --screensaver (<Name>.saver on macOS, <Name>.scr on Windows), a Windows game for Windows 10 too with --windows-10 on, desktop builds started on the host with --launch, and an iOS app or an Android APK installed on a device and started with --install and --launch); --progress writes the records of an operation, each stage a step and the started app's lines as output; info prints which engine made a built game; variants counts distinct shader variants per shipped material and checks build.max_variants_per_material when set; --help lists the platforms and their options",
                  "<project> --platform <platform> --out <dir> [--storefront steam|epic] [--allow-package-steps <package>]... [--profile <name>] [--textures-by-path auto|all|none|<folder,...>] [--runtime <dir>]... [--assembly <dll>]... [--library <dll>]... [--module <lib>]... [--census-module <lib>]... [--server] [--shaders-only [--device-table <name|file.json>]] [--load-player] [--clean] [--trust-extensions] [--verify-bake] [--symbols <dir>] [--code-base <build>] [--release | --development [--coreclr]] [--sequence <n>] [--revision <sha>] [--lock-wait <s>] [--signing-key env:<variable>|file:<path>] [--pack-key <pack>=env:<variable>|file:<path>]... [<the platform's options>]... [--base <build|index> [--reblock] [--store steam|<bytes>|<port store>]] [--json | --progress] [-- <the launched app's arguments>] | info <build folder | package> [--json] | variants <project> [--json]",
                  &jage::build::cmd_build, &jage::build::exporter_usage, Runs,
                  {.values = "platform storefront allow-package-steps profile textures-by-path sequence revision lock-wait store device-table",
                   .paths = "out runtime assembly library module census-module symbols code-base signing-key pack-key base",
                   .flags = "server shaders-only load-player clean trust-extensions verify-bake release development coreclr reblock json progress",
                   .more = &jage::build::exporter_option_kind});
JAGE_COMMAND("patch", "build", "the chunk-delta patch estimate against the last shipped build, with the budgets as a gate, the changed derivations and the inputs they came from, a check that only the engine (50 MB) or only code (20 MB) changed; a build's chunk index; a folder's signed manifest; a content patch published to an origin; a build rebased on a shipped one's game library and C++ modules; a newer engine runtime put into a finished build",
             "estimate --base <build|index> (--new <build|index> | --changed-deriver <name>...) [--store steam|<bytes>|<port store>] [--expect-zero] [--engine-only | --code-only] [--max-bytes <bytes>] [--json] | index <build> --out <index.json> [--chunk <bytes>] | manifest <folder> --out <dir> [--sequence <n>] | publish <build|manifest dir> --origin <dir> [--content <folder>] [--trusted-key <hex>] | code-base <build> --base <shipped build> [--symbols <dir>] | runtime <build> --runtime <dir> [--out <dir>] [--symbols <dir>] [--signing-key env:<variable>|file:<path>] [--json]", &jage::build::cmd_patch, None,
             {.values = "changed-deriver store max-bytes chunk sequence trusted-key",
              .paths = "base new out origin content symbols runtime signing-key",
              .flags = "expect-zero engine-only code-only json"});
JAGE_COMMAND("packs", "build", "validate packs.json: every shipped item in exactly one pack, no pack over the platform limit, every derived blob with its sources' pack rules, no shader in an encrypted pack, the layout hash",
             "validate <project> [--platform <name>]... [--development] [--json]", &jage::build::cmd_packs, None,
             {.values = "platform", .flags = "development json", .first = 1});
JAGE_COMMAND("verify", "build", "check a built game against its signed manifest: every file by its hash, every chunk of every pack against the pack's table, each mismatch named with the chunk's offset; the signature by default with the key the build's own player trusts, which the answer names",
             "<build | package> [--key <hex>] [--json]", &jage::build::cmd_verify, None,
             {.values = "key", .flags = "json"});
JAGE_COMMAND("release", "build", "verify a tagged release set and write SteamPipe app and depot build scripts, preview unless --upload, or an Epic BuildPatchTool upload script for a built storefront layout",
             "steam --app <id> --depot <platform>=<depot id>=<build dir>... --out <dir> [--tag <tag> --revision <sha> [--tag-revision <sha>] [--engine-revision <sha>] [--release-key <hex>] [--profile <name>] --scene-report <platform>[=<profile>]=<file>... [--framework-enabled] [--framework-checklist <file>]] [--branch <beta branch>] [--output <dir>] [--upload] [--json] | verify --tag <tag> --revision <sha> [--tag-revision <sha>] [--engine-revision <sha>] [--release-key <hex>] [--profile <name>] --depot <platform>=<depot id>=<build dir>... --scene-report <platform>[=<profile>]=<file>... [--framework-enabled] [--framework-checklist <file>] [--out <file>] [--json] | epic --organization <id> --product <id> --artifact <id> --client <id> --build <dir> --launch <relative executable> --out <dir> [--cloud <dir>] [--args <text>]", &jage::build::cmd_release, None,
             {.values = "app tag revision tag-revision engine-revision release-key profile branch organization product artifact client args",
              .paths = "depot out scene-report framework-checklist output build launch cloud",
              .flags = "framework-enabled upload json"});
JAGE_COMMAND("seal", "build", "seal a finished macOS bundle on the Mac that holds the certificate: every Mach-O its manifest marks signed and then the bundle with the identity, the hardened runtime and a timestamp, notarised and stapled; no build tree, no manifest key",
             "<bundle> --sign-identity <name|sha-1|dry-run> [--notarize [--notary-profile <keychain item>] [--notary-keychain <keychain file>]] [--entitlements <plist>] [--json]", &jage::build::cmd_seal, None,
             {.values = "sign-identity notary-profile",
              .paths = "notary-keychain entitlements",
              .flags = "notarize json",
              .first = 1});
JAGE_TEST_SCENE_PROBE("build", "build", &jage::build::probe_build);
