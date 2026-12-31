// The Android exporter: a client is an APK whose assets/ holds the layout and lib/<abi>/ its libraries, its census retargeted to SPIR-V (manual 28, "Android").
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <set>

#include "../../json_members.hpp"
#include "../builtin.hpp"
#include "../ilc.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Value;

bool matches_manifest_key(const ExportRuntime& rt, const std::string& library) {
    const Value* key = rt.json.find("manifest_key");
    if (key == nullptr || key->type() != core::json::Type::String) return false;
    const std::string_view expected = key->as_string();
    if (!expected.empty() && (expected.size() != 64 || expected.find_first_not_of("0123456789abcdef") != std::string_view::npos)) return false;
    platform::MappedFile file;
    if (!file.open(library) || file.bytes().empty()) return false;
    const std::string_view bytes(reinterpret_cast<const char*>(file.bytes().data()), file.bytes().size());
    constexpr std::string_view tag = "jage-manifest-key=";
    bool found = false;
    for (auto pos = bytes.find(tag); pos != std::string_view::npos; pos = bytes.find(tag, pos + tag.size())) {
        const auto rest = bytes.substr(pos + tag.size());
        if (rest.starts_with('\0')) continue;  // the exporter's search string can be linked into the player
        if (found || !rest.starts_with(expected) || !rest.substr(expected.size()).starts_with('\n')) return false;
        found = true;
    }
    return found;
}

std::string lib_folder_for(std::string_view abi) { return "../lib/" + std::string(abi); }

std::string package_direct(std::string_view dir) {
    const std::string apk = platform::join(std::string(dir), std::string(android::kTreeFolder) + "/assets");
    return platform::exists(platform::join(apk, "manifest.json")) ? apk : std::string();
}
std::string package_search(std::string_view) { return {}; }
std::string package_tree(std::string_view layout) { return apk_tree_of_layout(layout); }
bool package_step(std::string_view layout) { return !apk_tree_of_layout(layout).empty() || installed_package_layout(layout); }

std::string package_file_for(std::string_view abi, std::string_view layout, std::string_view listed) {
    const std::string lib = lib_folder_for(abi) + "/";
    if (!listed.starts_with(lib) || !installed_package_layout(layout)) return {};
    const platform::PackageRoots roots = platform::package_roots();
    const std::string_view rel = listed.substr(lib.size());
    // verify_package mounts lib/ with per-ABI subdirectories; on-device mount_package_libraries mounts lib/<kAbi>/ flat
    const std::string abi_dir = platform::join(roots.libraries, abi);
    if (platform::is_directory(abi_dir)) return platform::join(abi_dir, rel);
    return abi == android::kAbi ? platform::join(roots.libraries, rel) : std::string();
}
std::string package_file_arm64(std::string_view layout, std::string_view listed) { return package_file_for("arm64-v8a", layout, listed); }
std::string package_file_arm32(std::string_view layout, std::string_view listed) { return package_file_for("armeabi-v7a", layout, listed); }
std::string package_player_layout(std::string_view) { return {}; }

std::string preset_for_abi(std::string_view abi) { return abi == "armeabi-v7a" ? "android-arm32" : "android-arm64"; }

std::vector<std::string> default_abis() { return {"arm64-v8a", "armeabi-v7a"}; }

bool has_option(const BuildOptions& o, std::string_view name) {
    return std::any_of(o.exporter_options.begin(), o.exporter_options.end(), [&](const auto& kv) { return kv.first == name && !kv.second.empty(); });
}

constexpr ExporterOption kOptions[] = {{"sdk", "dir"}, {"jdk", "dir"}, {"keystore", "file"}, {"key-alias", "alias"}, {"keystore-pass-env", "variable"}, {"keystore-pass-file", "file"},
                                       {"bundle", ""}, {"bundletool", "file"}, {"bundle-signer", "apksigner|jarsigner"},
                                       {"install", "", true}, {"launch", "", true}, {"device", "serial|name", true}, {"launch-timeout", "seconds", true}};
constexpr std::string_view kRefused[] = {"keystore-pass", "ks-pass", "key-pass", "storepass"};

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    return buf;
}

class AndroidJob final : public ExportJob {
public:
    bool multi_runtime() const override { return true; }

    std::vector<std::string> wanted_abis(const core::json::Value* project_settings) const override {
        if (project_settings != nullptr && project_settings->type() == core::json::Type::Object) {
            const Value* player = project_settings->find("player");
            const Value* list = player != nullptr && player->type() == core::json::Type::Object ? player->find("android_abis") : nullptr;
            if (list != nullptr && list->type() == core::json::Type::Array && !list->as_array().empty()) {
                std::vector<std::string> out;
                bool ok = true;
                for (const Value& v : list->as_array()) {
                    if (v.type() != core::json::Type::String || !android::valid_abi(v.as_string()) || std::find(out.begin(), out.end(), v.as_string()) != out.end()) { ok = false; break; }
                    out.push_back(v.as_string());
                }
                if (ok) return out;
            }
        }
        return default_abis();
    }

    std::span<const ExportRuntime> runtimes() const override { return ordered_runtimes_.empty() ? std::span<const ExportRuntime>(in_.runtimes) : std::span<const ExportRuntime>(ordered_runtimes_); }

    // what the APK needs from the SDK, the JDK and the key is checked before anything is written
    bool check_options(std::string& error) override {
        signing_ = android::Signing{option("keystore"), option("key-alias"), option("keystore-pass-env"), option("keystore-pass-file")};
        std::string missing;
        const bool launch = !option("launch").empty(), install = launch || !option("install").empty();
        if (!option("device").empty() && !install) { error = "--device names where --install and --launch go: add one of them"; return false; }
        if (const std::string t = option("launch-timeout"); !t.empty()) {
            std::uint64_t s = 0;
            for (const char c : t) s = c >= '0' && c <= '9' && s < 1'000'000 ? s * 10 + static_cast<std::uint64_t>(c - '0') : 1'000'001;
            if (s == 0 || s > 86400) { error = "--launch-timeout takes seconds, 1 to 86400"; return false; }
            if (!launch) { error = "--launch-timeout is the time --launch waits for the app: add --launch"; return false; }
        }
        if (!in_.options->run_arguments.empty() && !launch) { error = "the arguments after -- go to the app --launch starts: add --launch"; return false; }
        for (const std::string& a : in_.options->run_arguments)
            if (a.ends_with("\\")) { error = "the app's argument '" + a + "' ends with a backslash, which am start reads as escaping the comma after it"; return false; }
        // the device is chosen before the build, so a wrong --device or a missing adb costs no build
        if (install && !check_device(error)) return false;
        if (!android::find_tools(option("sdk"), option("jdk"), tool_home(), tools_, missing)) { error = "an Android build needs " + missing; return false; }
        tools_.environment = android::child_environment(signing_);
        if (const std::string signer = option("bundle-signer"); !signer.empty() && std::ranges::find(android::kBundleSigners, signer) == std::end(android::kBundleSigners)) {
            error = "--bundle-signer is apksigner or jarsigner, not " + signer;
            return false;
        }
        if (!check_bundle_key(!option("bundle").empty(), error)) return false;
        if (option("bundle-signer") == "jarsigner" && signing_.release() && signing_.alias.empty()) { error = "--bundle-signer jarsigner names the key by its alias: add --key-alias"; return false; }
        // the switch's bundletool is checked before anything is written; the project's key is read in open
        if (!option("bundle").empty() && !android::find_bundletool(option("bundletool"), tool_home(), bundletool_, error)) return false;
        return android::check_signing(signing_, error);
    }

    bool check_device(std::string& error) {
        const DevicePlatformEntry* e = find_device_platform("android");
        if (e == nullptr || e->list == nullptr) { error = "this program carries no device launcher: jage build --install and --launch install and start an APK"; return false; }
        DeviceQuery q;
        q.device = option("device");
        q.project = in_.options->project;
        q.sdk = option("sdk");
        return choose_for_build("android", q, chosen_device_, error);
    }

    bool check_runtime(std::string& error) override {
        std::set<std::string> seen_abis;
        for (const ExportRuntime& rt : in_.runtimes) {
            if (!android::valid_abi(rt.abi)) {
                error = "the Android runtime at " + rt.dir + " has invalid or missing abi '" + rt.abi + "' in runtime.json (expected arm64-v8a or armeabi-v7a)";
                return false;
            }
            if (!seen_abis.insert(rt.abi).second) {
                error = "two Android runtimes were given for ABI " + rt.abi + "; pass --runtime once per ABI";
                return false;
            }
            const std::string library = platform::join(rt.dir, std::string(android::kPlayerLibrary));
            if (!platform::exists(library)) {
                error = "the runtime at " + rt.dir + " has no " + std::string(android::kPlayerLibrary) + "; build the target jage_player_runtime of the preset " + preset_for_abi(rt.abi);
                return false;
            }
            const std::string framework = platform::join(platform::join(rt.dir, "framework"), android::kPlayerLibrary);
            for (const std::string* player : {&library, &framework}) {
                if (player == &framework && !platform::exists(framework)) continue;
                if (!matches_manifest_key(rt, *player)) {
                    error = "the player " + *player + " for " + rt.abi + " has no matching manifest_key stamp for runtime.json. Rebuild jage_player_runtime of " + preset_for_abi(rt.abi);
                    return false;
                }
            }
            if (!android::check_keystore_trust(signing_, in_.release_key, error)) return false;
            // a development APK packs the Khronos validation layer each runtime carries, a release APK never (manual 28, "The validation layer")
            if (in_.options->development) {
                const std::string val = platform::join(rt.dir, std::string(android::kValidationFolder));
                if (!platform::exists(platform::join(val, std::string(android::kValidationLayer))) || !platform::exists(platform::join(val, "LICENSE.txt"))) {
                    error = "a development APK packs the Vulkan validation layer, and the runtime at " + rt.dir + " has no " + std::string(android::kValidationFolder) + "/" + std::string(android::kValidationLayer) + " with its LICENSE.txt; build the target jage_player_runtime of the preset " + preset_for_abi(rt.abi);
                    return false;
                }
            }
        }
        validation_ = in_.options->development;
        return true;
    }

    bool open(const core::json::Value& settings, const AppSettings& app, std::string& error) override {
        app_ = app;
        abis_ = app.android_abis.empty() ? default_abis() : app.android_abis;
        ordered_runtimes_.clear();
        for (const std::string& abi : abis_) {
            const auto it = std::find_if(in_.runtimes.begin(), in_.runtimes.end(), [&](const ExportRuntime& rt) { return rt.abi == abi; });
            if (it == in_.runtimes.end()) {
                error = "player.android_abis lists " + abi + ", and no Android runtime for " + abi + " was given: build jage_player_runtime of the preset " + preset_for_abi(abi) + " and pass --runtime <dir>";
                return false;
            }
            ordered_runtimes_.push_back(*it);
        }
        for (const ExportRuntime& rt : in_.runtimes) {
            if (std::find(abis_.begin(), abis_.end(), rt.abi) == abis_.end()) {
                error = "runtime at " + rt.dir + " is for Android ABI " + rt.abi + ", which player.android_abis does not list";
                return false;
            }
        }
        apk_file_ = app_file_name(app.name) + ".apk";
        aab_file_ = app_file_name(app.name) + ".aab";
        // the store bundle: the switch or player.android_bundle, with a bundletool of the pinned release
        bundle_ = !option("bundle").empty() || app.android_bundle;
        if (!bundle_ && !option("bundletool").empty()) { error = "--bundletool goes with --bundle or player.android_bundle"; return false; }
        if (!bundle_ && !option("bundle-signer").empty()) { error = "--bundle-signer goes with --bundle or player.android_bundle"; return false; }
        if (!check_bundle_key(bundle_, error)) return false;
        if (bundle_ && bundletool_.empty() && !android::find_bundletool(option("bundletool"), tool_home(), bundletool_, error)) return false;
        if (!android::read_apk_settings(settings, app, in_.options->sequence, in_.options->development, apk_, error)) return false;
        // the project's own Java, manifest parts and resources, each path checked before anything is written (manual 28, "A project's own Java")
        if (!android::read_project_java(settings, in_.project, apk_.package, apk_.java, error)) return false;
        // each declared package's own, after the project's in the declared order (manual 39, "A package's Android Java")
        std::vector<assets::GamePackage> packages;
        if (!assets::read_packages(in_.project, packages, error)) return false;
        for (const assets::GamePackage& p : packages) {
            if (p.android_java.is_null()) continue;
            android::ProjectJava part;
            if (!android::read_package_java(p.android_java, p.folder, p.name, apk_.package, part, error)) return false;
            if (!part.empty()) apk_.package_java.push_back(std::move(part));
        }
        if (!apk_.package_java.empty() && !android::check_java_owners(apk_, in_.project, error)) return false;
        // an AR app carries the ARCore SDK every runtime brings (manual 28, "ARCore")
        arcore_.clear();
        if (!app.android_ar.empty()) {
            for (const ExportRuntime& rt : ordered_runtimes_) {
                const std::string dir = platform::join(rt.dir, std::string(android::kArCoreFolder));
                Value arcore;
                std::string text;
                core::json::ParseError perr;
                if (!platform::read_text(platform::join(dir, "arcore.json"), text) || !core::json::parse(text, arcore, perr)) {
                    error = "player.android_ar is " + app.android_ar + ", and the runtime at " + rt.dir + " carries no ARCore SDK (" +
                            (text.empty() ? "cannot read " + platform::join(dir, "arcore.json") : platform::join(dir, "arcore.json") + ": " + perr.message) + "): build jage_player_runtime of the preset " + preset_for_abi(rt.abi);
                    return false;
                }
                const std::string min_ver = detail::string_or_empty(arcore, "min_apk_version");
                if (min_ver.empty()) { error = platform::join(dir, "arcore.json") + " names no min_apk_version"; return false; }
                for (const std::string_view lib : android::kArCoreLibraries)
                    if (!platform::exists(platform::join(dir, std::string(lib)))) { error = "the ARCore runtime at " + dir + " has no " + std::string(lib); return false; }
                if (apk_.arcore_min_apk_version.empty()) {
                    apk_.arcore_min_apk_version = min_ver;
                    arcore_ = dir;
                } else if (apk_.arcore_min_apk_version != min_ver) {
                    error = "the Android runtimes carry conflicting ARCore min_apk_version (" + apk_.arcore_min_apk_version + " vs " + min_ver + ")";
                    return false;
                }
            }
        }
        // the project's own native libraries, packed into lib/<abi>, checked per ABI with parity across all listed ABIs (manual 28, "Native libraries")
        native_libs_.clear();
        std::map<std::string, std::set<std::string>> lib_abis;
        for (const std::string& abi : abis_) {
            std::vector<std::string> libs;
            if (!android::native_libraries(settings, in_.project, abi, libs, error)) return false;
            for (const std::string& f : libs) {
                std::vector<std::uint8_t> bytes;
                if (!platform::read_file(f, bytes)) { error = "cannot read " + f; return false; }
                const std::string name(platform::file_name(f));
                if (!android::check_native_library(bytes, name, abi, error)) return false;
                lib_abis[name].insert(abi);
                native_libs_.emplace_back(abi, f);
            }
        }
        // every library named for one Android ABI must be provided for every ABI in player.android_abis
        for (const auto& [name, have] : lib_abis)
            for (const std::string& abi : abis_)
                if (!have.contains(abi)) {
                    error = "player.native_libraries: " + name + " has no library for Android ABI " + abi + " (listed in player.android_abis)";
                    return false;
                }
        return true;
    }

    std::string layout_folder() const override { return std::string(android::kTreeFolder) + "/assets"; }
    bool earlier_in_layout() const override { return true; }

    bool runtime_file_for(std::size_t runtime_index, std::string_view rel, LayoutFile& f) const override {
        const std::span<const ExportRuntime> rts = runtimes();
        if (runtime_index >= rts.size()) return false;
        const std::string lib = lib_folder_for(rts[runtime_index].abi);
        if (rel.find('/') == std::string_view::npos && rel.ends_with(".so")) { f.path = lib + "/" + std::string(rel); return true; }
        if (rel.starts_with(std::string(android::kValidationFolder) + "/")) {
            if (!validation_ || rel.substr(android::kValidationFolder.size() + 1) != android::kValidationLayer) return false;
            f.path = lib + "/" + std::string(android::kValidationLayer);
            return true;
        }
        if (rel.starts_with(std::string(android::kArCoreFolder) + "/")) {
            const std::string_view name = rel.substr(android::kArCoreFolder.size() + 1);
            if (arcore_.empty() || std::find(android::kArCoreLibraries.begin(), android::kArCoreLibraries.end(), name) == android::kArCoreLibraries.end()) return false;
            f.path = lib + "/" + std::string(name);
            return true;
        }
        return runtime_index == 0 && ExportJob::runtime_file(rel, f);
    }

    bool is_player(const LayoutFile& f) const override { return platform::file_name(f.path) == android::kPlayerLibrary; }

    std::string module_folder() const override { return lib_folder_for(abis_.empty() ? std::string_view("arm64-v8a") : std::string_view(abis_.front())); }
    // the system loads an APK's native code from lib/<abi>/lib<name>.so only
    bool check_module(std::string_view name, std::string& error) const override {
        if (name.starts_with("lib") && name.ends_with(".so")) return true;
        error = "an Android module is a shared library named lib<name>.so, not " + std::string(name);
        return false;
    }

    bool module_folder_for(const std::string& file, std::string& folder, std::string& error) const override {
        const std::string name(platform::file_name(file));
        if (!check_module(name, error)) return false;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(file, bytes)) { error = "no game code at " + file; return false; }
        std::string abi;
        if (!android::elf_abi(bytes, abi, error)) { error = "module " + name + " " + error; return false; }
        if (std::find(abis_.begin(), abis_.end(), abi) == abis_.end()) {
            error = "module " + name + " is built for Android ABI " + abi + ", which player.android_abis does not list";
            return false;
        }
        if (!android::check_native_library(bytes, name, abi, error)) {
            constexpr std::string_view kPrefix = "player.native_libraries: ";
            if (error.starts_with(kPrefix)) error.replace(0, kPrefix.size(), "module ");
            return false;
        }
        folder = lib_folder_for(abi);
        return true;
    }

    bool check_modules(std::span<const std::string> listed_modules, std::size_t& census_module_count, std::string& error) const override {
        std::map<std::string, std::set<std::string>> by_name;
        for (const std::string& listed : listed_modules) {
            constexpr std::string_view kPrefix = "../lib/";
            if (!listed.starts_with(kPrefix)) continue;
            const std::string_view rest = std::string_view(listed).substr(kPrefix.size());
            const std::size_t slash = rest.find('/');
            if (slash == std::string_view::npos) continue;
            by_name[std::string(rest.substr(slash + 1))].insert(std::string(rest.substr(0, slash)));
        }
        for (const auto& [name, have] : by_name)
            for (const std::string& abi : abis_)
                if (!have.contains(abi)) {
                    error = "module " + name + " has no binary for Android ABI " + abi + ": pass --module for every ABI in player.android_abis";
                    return false;
                }
        census_module_count = by_name.size();
        return true;
    }

    std::vector<NativeBuildTarget> native_targets() const override {
        std::vector<NativeBuildTarget> out;
        for (const ExportRuntime& rt : ordered_runtimes_) {
            NativeBuildTarget t;
            t.abi = rt.abi;
            t.runtime = rt.dir;
            t.game_file = lib_folder_for(rt.abi) + "/" + std::string(android::kGameLibrary);
            for (const auto& [abi, file] : native_libs_)
                if (abi == rt.abi) t.native_libraries.emplace_back(platform::file_name(file));
            out.push_back(std::move(t));
        }
        return out;
    }

    bool add_native_game(LayoutFile& game, std::string& error) override { return android::check_game_library(game.source, error); }
    bool add_native_pack_files(const NativeBuildTarget& target, std::span<const std::string> files, std::string& error) override {
        if (files.empty()) { error = "the NativeAOT compile for " + target.abi + " kept no " + std::string(android::kDotnetJavaClasses) + ", the Java classes .NET's cryptography calls"; return false; }
        if (dotnet_classes_.empty()) dotnet_classes_ = files.front();
        return true;
    }

    bool add_code(std::vector<LayoutFile>& files, const std::function<bool(const std::string&, const std::string&)>& add, std::string& error) override {
        for (const auto& [abi, f] : native_libs_) {
            const std::string folder = lib_folder_for(abi);
            const std::string path = folder + "/" + std::string(platform::file_name(f));
            if (std::any_of(files.begin(), files.end(), [&](const LayoutFile& x) { return same_file_name(x.path, path); })) { error = "player.native_libraries: " + std::string(platform::file_name(f)) + " is the name of a library the build packs itself"; return false; }
            if (!add(f, folder)) return false;
        }
        return true;
    }

    // an APK packs its own per ABI in add_code
    std::optional<std::string> native_library_key() const override { return std::nullopt; }
    // the --sdk option only: find_ndk takes the module and the environment after it
    std::string native_sdk() const override { return option("sdk"); }
    std::vector<std::string> notice_features() const override {
        std::vector<std::string> features;
        if (!arcore_.empty()) features.emplace_back("arcore");
        if (validation_) features.emplace_back("validation");
        return features;
    }

    void owned(std::set<std::string>& listed) const override {
        listed.insert({apk_file_, std::string(android::kDebugKeystore)});
        if (bundle_) listed.insert(aab_file_);
    }
    bool reserved(std::string_view path) const override { return path.starts_with(std::string(android::kTreeFolder) + "/") || keep(path); }
    bool keep(std::string_view path) const override { return path.starts_with(std::string(android::kWorkFolder) + "/"); }
    // an APK of an earlier product name was the build's own
    bool earlier_own(std::string_view path, bool earlier) const override { return earlier && (path.ends_with(".apk") || path.ends_with(".aab")) && path.find('/') == std::string_view::npos; }

    // the APK from the unpacked tree: manifest, theme, icon, the shell, the zip, zipalign, apksigner
    bool package(BuildResult& result, std::string& stage, std::string& error) override {
        android::ApkJob job{tools_, signing_, apk_, in_.project, app_, in_.out, apk_file_, arcore_, dotnet_classes_, {}};
        if (bundle_) {
            job.bundle = android::BundleJob{bundletool_, aab_file_, app_.android_asset_packs, {}};
            job.bundle.jarsigner = option("bundle-signer") == "jarsigner";
        }
        android::PackageInputs prepared;
        if (!android::prepare_package(job, prepared, error)) return false;
        android::ApkResult packed;
        if (!android::package_apk(job, prepared, packed, error)) return false;
        result.app = packed.apk;
        result.app_signing = packed.key;
        result.report.emplace_back("apk", Value(packed.apk));
        result.report.emplace_back("apk_size", Value(packed.size));
        result.report.emplace_back("android_package", Value(apk_.package));
        result.report.emplace_back("apk_assets", Value(packed.assets));
        result.report.emplace_back("apk_libraries", Value(packed.libraries));
        core::json::Array abi_array;
        for (const std::string& abi : abis_) abi_array.emplace_back(abi);
        result.report.emplace_back("android_abis", Value(std::move(abi_array)));
        // where the SDK, the JDK and the NDK of a C# game came from (manual 28, "Platform modules")
        core::json::Object found{{"sdk", Value(core::json::Object{{"path", Value(tools_.sdk)}, {"source", Value(tools_.sdk_source)}})},
                                 {"jdk", Value(core::json::Object{{"path", Value(tools_.jdk)}, {"source", Value(tools_.jdk_source)}})}};
        android::Ndk ndk;
        std::string ndk_error;
        const Value* aot = in_.runtimes.empty() ? nullptr : in_.runtimes.front().json.find("aot");
        if (!result.game_library.empty() && aot != nullptr && android::find_ndk(option("sdk"), detail::string_or_empty(*aot, "ndk_version"), tool_home(), ndk, ndk_error))
            found.emplace_back("ndk", Value(core::json::Object{{"path", Value(ndk.root)}, {"source", Value(ndk.source)}}));
        result.report.emplace_back("android_tools", Value(std::move(found)));
        char line[160];
        std::snprintf(line, sizeof(line), ", %" PRIu64 " assets, %" PRIu64 " native libraries, aligned to 16 KB, signed with scheme v2 and v3 by the ", packed.assets, packed.libraries);
        result.report_lines.push_back("  apk " + packed.apk + ": " + mib(packed.size) + line + packed.key + " key");
        if (bundle_) report_bundle(packed.bundle, result);
        // the counts over the project and its packages, a line for each owner with parts
        std::size_t counts[5] = {};
        core::json::Array package_names;
        for (const android::ProjectJava* java : android::java_owners(apk_)) {
            if (java->empty()) continue;
            std::size_t fragments = 0;
            for (const std::string* f : {&java->manifest_top, &java->manifest_application, &java->manifest_activity}) fragments += f->empty() ? 0u : 1u;
            const std::size_t own[5] = {java->sources.size(), java->libraries.size(), java->resource_files.size(), fragments, java->activity_attributes.size()};
            for (std::size_t i = 0; i < 5; ++i) counts[i] += own[i];
            if (!java->name.empty()) package_names.emplace_back(java->name);
            result.report_lines.push_back("  " + (java->name.empty() ? std::string("project") : "package " + java->name) + " java: " + std::to_string(own[0]) + " sources, " + std::to_string(own[1]) + " libraries, " +
                                          std::to_string(own[2]) + " resources, " + std::to_string(own[3]) + " manifest fragments, " + std::to_string(own[4]) + " activity attributes, " +
                                          std::to_string(packed.dex_files) + " dex files");
        }
        if (counts[0] + counts[1] + counts[2] + counts[3] + counts[4] != 0) {
            const auto count = [](std::size_t n) { return Value(static_cast<std::uint64_t>(n)); };
            core::json::Object java{{"sources", count(counts[0])}, {"libraries", count(counts[1])}, {"resources", count(counts[2])},
                                    {"manifest_fragments", count(counts[3])}, {"activity_attributes", count(counts[4])}, {"dex_files", Value(packed.dex_files)}};
            if (!package_names.empty()) java.emplace_back("packages", Value(std::move(package_names)));
            result.report.emplace_back("android_java", Value(std::move(java)));
        }
        // kiosk only: the exact adb shell dpm provisioning command
        if (const std::string command = android::device_owner_command(apk_, chosen_device_.id); !command.empty()) {
            result.report.emplace_back("android_device_owner_command", Value(command));
            result.report_lines.push_back(command);
        }
        stage = "apk";
        return true;
    }

private:
    // the bundle's lines and --json members, and the warnings of a bundle Google Play would not take as it is
    void report_bundle(const android::BundleResult& b, BuildResult& result) const {
        result.report.emplace_back("aab", Value(b.aab));
        result.report.emplace_back("aab_size", Value(b.size));
        result.report.emplace_back("aab_base_size", Value(b.base_size));
        core::json::Array packs;
        std::string pack_text;
        for (const android::AssetPackResult& p : b.asset_packs) {
            packs.emplace_back(core::json::Object{{"name", Value(p.name)}, {"size", Value(p.size)}, {"files", Value(p.files)}});
            pack_text += (pack_text.empty() ? " (" : ", ") + p.name + " " + mib(p.size);
        }
        result.report.emplace_back("aab_asset_packs", Value(std::move(packs)));
        result.report.emplace_back("aab_signing", Value(b.key));
        result.report.emplace_back("aab_signer", Value(b.signer));
        result.report.emplace_back("aab_bundletool", Value(bundletool_));
        result.report.emplace_back("aab_milliseconds", Value(b.milliseconds));
        result.report_lines.push_back("  aab " + b.aab + ": " + mib(b.size) + ", base module " + mib(b.base_size) + " unpacked, " + std::to_string(b.asset_packs.size()) + " asset packs" +
                                      (pack_text.empty() ? std::string() : pack_text + ")") + ", JAR signature by " + b.signer + " with the " + b.key + " key, " + std::to_string(b.milliseconds) +
                                      " ms, bundletool " + bundletool_);
        if (b.key != "release") result.warnings.push_back("the bundle is signed with the debug key, which Google Play does not accept: pass --keystore with the upload key");
        if (in_.options->development) result.warnings.push_back("a development bundle is debuggable: Google Play takes it through internal app sharing only");
        if (in_.options->sequence == 0) result.warnings.push_back("the bundle's versionCode is 1: Google Play takes each versionCode once, pass --sequence <n>");
    }
    // a release bundle goes to the store and is signed with its upload key; the debug key signs test and development bundles
    bool check_bundle_key(bool bundle, std::string& error) const {
        if (!bundle || !in_.options->release || signing_.release()) return true;
        error = std::string(android::kReleaseBundleKey);
        return false;
    }
    std::string option(std::string_view name) const {
        std::string value;
        for (const auto& [k, v] : in_.options->exporter_options) if (k == name) value = v;
        return value;
    }
    android::Tools tools_;
    android::Signing signing_;
    android::ApkSettings apk_;
    AppSettings app_;
    std::vector<std::string> abis_;
    std::vector<ExportRuntime> ordered_runtimes_;
    std::string apk_file_, arcore_;
    std::string dotnet_classes_;  // a C# client: the runtime pack's Java classes of .NET's cryptography, one jar for every ABI
    std::string aab_file_, bundletool_;
    bool bundle_ = false;
    bool validation_ = false;
    std::vector<std::pair<std::string, std::string>> native_libs_;
};

class AndroidExporter final : public Exporter {
public:
    std::string_view name() const override { return "android"; }
    std::string_view display_name() const override { return "Android"; }
    std::string_view family() const override { return "mobile"; }
    bool server() const override { return false; }
    std::span<const ExporterOption> options() const override { return kOptions; }
    bool launches(const BuildOptions& o) const override { return o.platform == name() && (has_option(o, "install") || has_option(o, "launch")); }
    // the device launcher the host tools register: a program without them (a player) carries none
    bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) const override {
        const DevicePlatformEntry* e = find_device_platform(name());
        if (e == nullptr || e->launch == nullptr) { exit_code = 1; error = "this program carries no device launcher: jage build --install and --launch install and start an APK"; return false; }
        return e->launch(o, r, json, report, exit_code, error);
    }
    RefusedOptions refused() const override { return {kRefused, "a keystore's password is never an argument, it would show in the process list; use --keystore-pass-env <variable> or --keystore-pass-file <file>"}; }
    // the census plays within the limits every Vulkan device has, so any host makes the same list, and compiles for Vulkan's SPIR-V
    CensusTraits census(std::string_view) const override { return {true, "spirv", "vulkan-core", {}, true}; }
    // every APK uses its Android runtimes' catalogues: the NDK's libraries and the engine's player dependencies
    bool host_notices() const override { return false; }
    // the NDK's clang, lld and Bionic sysroot link the NativeAOT library on every host the NDK ships for
    std::string csharp_refused(std::string_view) const override { return {}; }
    bool csharp_from_engine() const override { return true; }
    std::string native_game_file() const override { return lib_folder_for("arm64-v8a") + "/" + std::string(android::kGameLibrary); }

    // Android's RIDs: no app host, a soname the system loads by, the compiler package without its RID-specific dependency, the NDK's clang, JNI_OnLoad (manual 22, "Android")
    bool native_target(const NativeGame& game, const core::json::Value& aot, NativeTarget& out, std::string& error) const override {
        Value rt;
        std::string text;
        core::json::ParseError perr;
        const bool read = platform::read_text(platform::join(game.runtime, "runtime.json"), text) && core::json::parse(text, rt, perr);
        if (!read || rt.find("platform") == nullptr || rt.find("platform")->as_string() != name()) { error = "the runtime at " + game.runtime + " is no Android runtime"; return false; }
        const std::string runtime_version = detail::string_or_empty(aot, "runtime_version");
        const std::string rid = detail::string_or_empty(aot, "rid");
        std::string triple;
        if (rid == "android-arm64") triple = "aarch64-linux-android" + std::to_string(android::kMinSdk);
        else if (rid == "android-arm") triple = "armv7a-linux-androideabi" + std::to_string(android::kMinSdk);
        else if (rid.starts_with("linux-bionic-")) { error = android::bionic_rid_refusal(rid, game.runtime); return false; }
        else { error = "unsupported Android NativeAOT RID '" + rid + "' in " + game.runtime + "/runtime.json"; return false; }
        android::Ndk ndk;
        if (!android::find_ndk(game.platform_sdk, detail::string_or_empty(aot, "ndk_version"), tool_home(), ndk, error)) return false;
        const detail::IlcWithoutRidGraph ilc(runtime_version);
        out.project = "  <PropertyGroup>\n    <UseAppHost>false</UseAppHost>\n" + ilc.properties + "  </PropertyGroup>\n"
                      "  <ItemGroup>\n    <LinkerArg Include=\"-Wl,-soname," + std::string(android::kGameLibrary) + "\" />\n  </ItemGroup>\n" + ilc.target;
        // the SDK lists android-arm64 for NativeAOT and resolves android-arm to its parent linux-bionic-arm's pack, with which the publish fails: name the RID's own
        if (rid == "android-arm")
            out.project += "  <Target Name=\"JageAndroidArmRuntimePack\" BeforeTargets=\"ProcessFrameworkReferences\">\n    <ItemGroup>\n"
                           "      <KnownRuntimePack Condition=\"'%(KnownRuntimePack.TargetFramework)' == 'net10.0' and '%(KnownRuntimePack.RuntimePackLabels)' == 'NativeAOT'\">\n"
                           "        <RuntimePackRuntimeIdentifiers>%(KnownRuntimePack.RuntimePackRuntimeIdentifiers);android-arm</RuntimePackRuntimeIdentifiers>\n"
                           "      </KnownRuntimePack>\n    </ItemGroup>\n  </Target>\n";
        // .NET's Android cryptography calls Java: its classes are cached in JNI_OnLoad, which the player runs after loading the library (manual 22, "Android")
        out.entry = "    [System.Runtime.InteropServices.DllImport(\"libSystem.Security.Cryptography.Native.Android\")]\n"
                    "    private static extern int AndroidCryptoNative_InitLibraryOnLoad(nint vm, nint reserved);\n"
                    "    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"" + std::string(android::kGameJavaLoad) + "\")]\n"
                    "    public static int JavaLoad(nint vm, nint reserved) => AndroidCryptoNative_InitLibraryOnLoad(vm, reserved);\n";
        out.pack_files = {"runtimes/" + rid + "/native/" + std::string(android::kDotnetJavaClasses)};
        out.key = ndk.version + "\n" + triple + "\n";
        // the runtime pack of the Android RID and the NDK's clang, lld and sysroot for the engine's minimum API level
        out.properties = {"DisableUnsupportedError=true", "CppCompilerAndLinker=" + ndk.clang, "ObjCopyName=" + ndk.objcopy, "TargetTriple=" + triple};
        return true;
    }

    std::vector<HostTool> host_tools(const core::json::Value& runtime) const override {
        std::vector<HostTool> tools{{"Android SDK build-tools", std::string(android::kBuildTools), "aapt2, d8, zipalign and apksigner pack and sign the APK (--sdk, the android module or ANDROID_HOME)"},
                                    {"Android SDK platform", std::string(android::kPlatform), "android.jar, which the shell compiles and the resources link against"},
                                    {"JDK", "17 or newer", "runs d8 and apksigner (--jdk, the android module or JAVA_HOME)"}};
        const Value* aot = runtime.find("aot");
        if (const std::string ndk = aot != nullptr ? detail::string_or_empty(*aot, "ndk_version") : std::string(); !ndk.empty())
            tools.push_back({"Android NDK", ndk, "links a C# game's NativeAOT library for Bionic (the --sdk folder's ndk, the android module, ANDROID_NDK_ROOT or ANDROID_HOME's ndk folder)"});
        return tools;
    }

    bool verifies(std::string_view path) const override { return path.ends_with(".apk") && platform::exists(std::string(path)) && !platform::is_directory(std::string(path)); }
    // an APK file: checked as the installed package the device's player reads
    bool verify(std::string_view path, std::string_view public_key, VerifyReport& out, std::string& error) const override { return android::verify_package(path, public_key, out, error); }

    bool check_settings(const AppSettings& s, std::string& error) const override {
        if (!s.android_package.empty() && !android::valid_package(s.android_package)) {
            error = "player.android_package " + s.android_package + " is no Android package name: two or more parts joined by periods, each a letter followed by letters, digits or underscores, no Java keyword";
            return false;
        }
        if (!s.orientation.empty() && std::find(android::kOrientations.begin(), android::kOrientations.end(), s.orientation) == android::kOrientations.end()) {
            error = "player.orientation " + s.orientation + " is none of";
            for (const std::string_view o : android::kOrientations) error += " " + std::string(o);
            return false;
        }
        if (!s.android_ar.empty() && std::find(android::kArModes.begin(), android::kArModes.end(), s.android_ar) == android::kArModes.end()) {
            error = "player.android_ar " + s.android_ar + " is neither required nor optional";
            return false;
        }
        std::set<std::string> seen;
        for (const std::string& abi : s.android_abis) {
            if (!android::valid_abi(abi)) { error = "player.android_abis names " + abi + ": Android ABIs are arm64-v8a and armeabi-v7a"; return false; }
            if (!seen.insert(abi).second) { error = "player.android_abis names " + abi + " twice"; return false; }
        }
        return true;
    }
    std::string derived_setting(std::string_view field, const AppSettings& s) const override { return field == "android_package" ? android::package_from_identifier(s.identifier) : std::string(); }

protected:
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<AndroidJob>(); }
};

}  // namespace

std::string apk_tree_of_layout(std::string_view layout) {
    const std::string dir = platform::normalize(layout);
    const std::string tail = "/" + std::string(android::kTreeFolder) + "/assets";
    return dir.ends_with(tail) ? dir.substr(0, dir.size() - std::string_view("/assets").size()) : std::string();
}

namespace detail {

const Exporter& android_exporter() noexcept {
    static const AndroidExporter exporter;
    return exporter;
}

const LayoutForm kPackageForm{&package_direct, &package_search, &package_tree, "../lib/arm64-v8a/", &package_step, &package_file_arm64, &package_player_layout, false};
const LayoutForm kPackageFormArm32{&package_direct, &package_search, &package_tree, "../lib/armeabi-v7a/", &package_step, &package_file_arm32, &package_player_layout, false};

}  // namespace detail
}  // namespace jage::build
