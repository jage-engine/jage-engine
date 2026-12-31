// The iOS exporter: a client is an app bundle, flat on a device and in the simulator, a Mac bundle for Mac Catalyst; its shaders Metal libraries for the SDK (manual 28, "iOS").
#include <algorithm>
#include <array>
#include <cstdlib>

#include "../../json_members.hpp"
#include "../builtin.hpp"
#include "ios_internal.hpp"
#include "jage/assets/app_icon.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using core::json::Value;
using ios::Variant;

constexpr ExporterOption kOptions[] = {{"simulator", ""},
                                       {"catalyst", ""},
                                       {"bundle-id", "id", false, core::OptionKind::Value},
                                       {"identity", "name|sha-1", false, core::OptionKind::Value},
                                       {"provisioning-profile", "file", false, core::OptionKind::Path},
                                       {"team", "id", false, core::OptionKind::Value},
                                       {"install", "", true},
                                       {"launch", "", true},
                                       {"device", "udid|name", true, core::OptionKind::Value},
                                       {"launch-timeout", "seconds", true, core::OptionKind::Value}};
constexpr std::string_view kFrameworks = "Frameworks";

std::string option_of(const BuildOptions& o, std::string_view name) {
    std::string value;
    for (const auto& [k, v] : o.exporter_options) if (k == name) value = v;
    return value;
}
Variant variant_of(const BuildOptions& o) { return !option_of(o, "catalyst").empty() ? Variant::Catalyst : !option_of(o, "simulator").empty() ? Variant::Simulator : Variant::Device; }

std::string report_text(const BuildResult& r, std::string_view key) {
    for (const auto& [k, v] : r.report) if (k == key && v.type() == core::json::Type::String) return v.as_string();
    return {};
}

// a flat bundle: <Name>.app holds the manifest beside its executable
std::string ios_direct(std::string_view) { return {}; }
std::string ios_search(std::string_view dir) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(std::string(dir), entries)) return {};
    // in name order, whatever order the file system lists
    std::sort(entries.begin(), entries.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
    for (const platform::FileInfo& e : entries) {
        const std::string app = platform::join(std::string(dir), e.name);
        if (e.directory && e.name.ends_with(".app") && platform::exists(platform::join(app, "manifest.json"))) return app;
    }
    return {};
}
std::string ios_container(std::string_view layout) {
    const std::string dir = platform::normalize(layout);
    return dir.ends_with(".app") ? dir : bundle_of_layout(dir);
}
// a Catalyst bundle's code steps from Contents/Resources to Contents/Frameworks; a macOS bundle's Info.plist names no UIDeviceFamily
bool ios_step(std::string_view layout) {
    const std::string app = bundle_of_layout(layout);
    std::string plist;
    return !app.empty() && platform::read_text(platform::join(app, "Contents/Info.plist"), plist) && plist.find("<key>UIDeviceFamily</key>") != std::string::npos;
}
// an iOS app's package: its libraries are its bundle's Frameworks, and no archive holds them (an APK names its own)
std::string ios_package_file(std::string_view layout, std::string_view listed) {
    const platform::PackageRoots roots = platform::package_roots();
    if (!roots.archive.empty() || !platform::normalize(roots.libraries).ends_with("/Frameworks") || !installed_package_layout(layout)) return {};
    for (const std::string_view prefix : {std::string_view("Frameworks/"), std::string_view("../Frameworks/")})
        if (listed.starts_with(prefix)) return platform::join(platform::package_roots().libraries, listed.substr(prefix.size()));
    return {};
}
std::string ios_player_layout(std::string_view) { return {}; }

class IosJob final : public ExportJob {
public:
    bool check_options(std::string& error) override {
        const BuildOptions& o = *in_.options;
        if (!option_of(o, "simulator").empty() && !option_of(o, "catalyst").empty()) { error = "--simulator and --catalyst exclude each other: one build makes one bundle"; return false; }
        if (host_platform() != "macos") { error = "an iOS build runs Xcode's metal toolchain, codesign and simctl, which run on macOS only: build it on a Mac with Xcode"; return false; }
        signing_ = ios::detail::Signing{option_of(o, "identity"), option_of(o, "provisioning-profile"), option_of(o, "team")};
        install_ = !option_of(o, "install").empty();
        launch_ = !option_of(o, "launch").empty();
        device_ = option_of(o, "device");
        if (variant() == Variant::Catalyst && (install_ || !device_.empty())) { error = "a Mac Catalyst app runs from its build folder on this Mac: --launch starts it, and it takes neither --install nor --device"; return false; }
        // --launch starts the bundle this build made: it installs it first
        if (variant() != Variant::Catalyst && launch_) install_ = true;
        if (!device_.empty() && !install_ && !launch_) { error = "--device names where --install and --launch go: add one of them"; return false; }
        if (const std::string t = option_of(o, "launch-timeout"); !t.empty()) {
            std::uint64_t s = 0;
            for (const char c : t) s = c >= '0' && c <= '9' && s < 1'000'000 ? s * 10 + static_cast<std::uint64_t>(c - '0') : 1'000'001;
            if (s == 0 || s > 86400) { error = "--launch-timeout takes seconds, 1 to 86400"; return false; }
        }
        if (!o.run_arguments.empty() && !launch_) { error = "the arguments after -- go to the app --launch starts: add --launch"; return false; }
        // a device the install cannot reach is said before the build, with the list's reason; the deploy goes to this one or stops
        DeviceQuery q;
        q.device = device_;
        return variant() != Variant::Device || !install_ || choose_for_build("ios", q, chosen_device_, error);
    }

    std::string runtime_variant() const override { return std::string(ios::variant_sdk(variant())); }

    bool check_runtime(std::string& error) override {
        const std::string player = platform::join(in_.runtime, "jage-player");
        std::vector<std::uint8_t> bytes;
        std::uint32_t platform_id = 0;
        std::string minimum;
        if (!platform::read_file(player, bytes) || !ios::macho_build_version(bytes, platform_id, minimum) || platform_id != ios::variant_platform(variant())) {
            error = "the runtime at " + in_.runtime + " holds no " + std::string(ios::variant_sdk(variant())) + " player (LC_BUILD_VERSION platform " + std::to_string(ios::variant_platform(variant())) + "); build jage_player_runtime of the preset " +
                    std::string(ios::variant_preset(variant()));
            return false;
        }
        return true;
    }

    // the census plays on this Mac's Metal device; its requests compile here into libraries for the variant's SDK
    bool prepare_shaders(bool, std::string_view graphics, BuildResult&, std::string& error) override {
        if (graphics != "metal") return true;
        if (!find_metal_toolchain("/usr/bin/xcrun", ios::kMinimumOs, toolchain_, error)) { error = "an iOS client's shaders ship as Metal libraries: " + error; return false; }
        toolchain_.target = variant() == Variant::Device ? "-mios-version-min=" + std::string(ios::kMinimumOs)
                          : variant() == Variant::Simulator ? "-mios-simulator-version-min=" + std::string(ios::kMinimumOs)
                                                           : "--target=air64-apple-ios" + std::string(ios::kMinimumOs) + "-macabi";
        metal_ = true;
        libraries_ = metal_stage_libraries(toolchain_, census_made_);
        return true;
    }

    bool open(const core::json::Value& settings, const AppSettings& app, std::string& error) override {
        app_ = app;
        launch_color_ = ios::launch_background_color(settings, in_.profile_settings);
        if (!check_apple_version(app.version, error)) return false;
        // the closure's iOS parts (manual 45, "In an iOS bundle"): usage texts into player.usage, allowed Info.plist keys after the engine's
        std::vector<assets::GamePackage> closure;
        if (!assets::read_packages(in_.project, closure, error)) return false;
        plist_extra_.clear();
        camera_usage_package_.clear();
        for (const assets::GamePackage& p : closure) {
            for (const auto& [use, text] : p.ios_usage) {
                if (!ios::known_use(use)) { error = "package " + p.name + ": ios.usage." + use + " is no use: the uses are camera, local_network, microphone, photo_library and photo_album"; return false; }
                if (std::ranges::any_of(app_.usage, [&](const auto& u) { return u.first == use; })) { error = "package " + p.name + " gives ios.usage." + use + ", which player.usage or another package gives as well"; return false; }
                app_.usage.emplace_back(use, text);
                if (use == "camera") camera_usage_package_ = p.name;
            }
            if (p.ios_plist.type() == core::json::Type::Object)
                for (const auto& [key, value] : p.ios_plist.as_object()) {
                    if (const auto it = std::ranges::find(plist_extra_, key, &ios::PlistEntry::key); it != plist_extra_.end()) { error = "packages " + it->owner + " and " + p.name + " both name the Info.plist key " + key; return false; }
                    ios::PlistEntry entry{p.name, key, value};
                    if (!ios::check_package_plist_key(entry, p.ios_plist_grants, error)) return false;
                    plist_extra_.push_back(std::move(entry));
                }
        }
        std::sort(app_.usage.begin(), app_.usage.end());
        if (!app_.ios_ar.empty()) {
            if (variant() == Variant::Catalyst && app_.ios_ar == "required") {
                error = "player.ios_ar is required, which Mac Catalyst does not support: build for an iOS device or simulator, or set player.ios_ar to optional";
                return false;
            }
            const bool has_camera_usage = std::any_of(app_.usage.begin(), app_.usage.end(), [](const auto& kv) { return kv.first == "camera" && !kv.second.empty(); });
            if (!has_camera_usage) {
                error = "player.ios_ar is " + app_.ios_ar + ", which requires player.usage.camera or a package's ios.usage.camera for NSCameraUsageDescription";
                return false;
            }
        }
        app_name_ = app_file_name(app.name);
        if (!ios::bundle_id(option_of(*in_.options, "bundle-id"), app, project_name(), bundle_id_, error)) return false;
        storage_warnings_.clear();
        if (!read_storage_settings(settings, in_.profile_settings, storage_, error)) return false;
        if (!validate_apple_storage_settings("ios", bundle_id_, storage_, icloud_container_, error, &storage_warnings_)) return false;
        if (!ios::detail::check_signing(variant(), signing_, bundle_id_, in_.options->release, identity_, profile_, error)) return false;
        if (!icloud_container_.empty() && !identity_.hash.empty() &&
            !validate_apple_icloud_entitlements(profile_.entitlements, icloud_container_, "the provisioning profile \"" + profile_.name + "\"", error))
            return false;
        const auto merge_bool_plist = [&](std::string_view key, bool val) {
            const auto it = std::ranges::find(plist_extra_, key, &ios::PlistEntry::key);
            if (it != plist_extra_.end()) {
                if (it->value.type() != core::json::Type::Bool || it->value.as_bool() != val) {
                    error = "package " + it->owner + " sets Info.plist key " + std::string(key) + " contrary to settings.storage.apple";
                    return false;
                }
                return true;
            }
            plist_extra_.push_back(ios::PlistEntry{"settings.storage.apple", std::string(key), Value(val)});
            return true;
        };
        if (storage_.apple.file_sharing_explicit && !merge_bool_plist("UIFileSharingEnabled", storage_.apple.file_sharing)) return false;
        if (storage_.apple.documents_in_place_explicit && !merge_bool_plist("LSSupportsOpeningDocumentsInPlace", storage_.apple.documents_in_place)) return false;
        {
            const auto find_bool = [&](std::string_view key) {
                const auto it = std::ranges::find(plist_extra_, key, &ios::PlistEntry::key);
                return it != plist_extra_.end() && it->value.type() == core::json::Type::Bool && it->value.as_bool();
            };
            if (find_bool("LSSupportsOpeningDocumentsInPlace") && !find_bool("UIFileSharingEnabled") && storage_warnings_.empty()) {
                storage_warnings_.push_back("Info.plist sets LSSupportsOpeningDocumentsInPlace without UIFileSharingEnabled: documents open in place from document providers or registered document types, but the local Documents folder is not exposed in the Files app");
            }
        }
        if (variant() == Variant::Device && install_ && identity_.hash.empty()) {
            error = std::string(launch_ ? "--launch installs" : "--install puts") + " the bundle on a device, which installs only a bundle signed for it: add --identity and --provisioning-profile (manual 28, \"A device for the first time\")";
            return false;
        }
        // a package key the engine writes is refused before anything is written
        std::string probe;
        return ios::info_plist(ios::Bundle{app_, app_name_, bundle_id_, std::string(12, '0'), in_.options->sequence, variant(), app_.orientations, storage_plist()}, plist_extra_, probe, error);
    }

    std::string layout_folder() const override { return catalyst() ? app_rel() + "/Contents/Resources" : app_rel(); }
    bool earlier_in_layout() const override { return true; }

    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        const bool exe = rel == "jage-player";
        const bool library = rel.find('/') == std::string_view::npos && rel.ends_with(".dylib");
        f.path = exe ? (catalyst() ? "../MacOS/" + app_name_ : app_name_) : library ? module_folder() + "/" + std::string(rel) : std::string(rel);
        f.executable = exe;
        f.code_signed = exe || library;
        return true;
    }

    std::string module_folder() const override { return catalyst() ? "../" + std::string(kFrameworks) : std::string(kFrameworks); }
    bool check_module(std::string_view name, std::string& error) const override {
        if (name.ends_with(".dylib")) return true;
        error = "an iOS module is a dynamic library named <name>.dylib, not " + std::string(name);
        return false;
    }

    // every library of the bundle is built for the variant, and its signature is the bundle's: listed with its bytes before it
    bool add_code(std::vector<LayoutFile>& files, const std::function<bool(const std::string&, const std::string&)>&, std::string& error) override {
        for (LayoutFile& f : files)
            if (f.cls == "code" && f.path.ends_with(".dylib") && !check_code(f, "the module ", ": build it with the preset " + std::string(ios::variant_preset(variant())) + " and name that library with --module", error)) return false;
        return true;
    }

    // the C# game's NativeAOT library sits with the modules in Frameworks, the one place a bundle's code loads from
    std::string native_game_file() const override { return module_folder() + "/JageGame.dylib"; }
    bool add_native_game(LayoutFile& game, std::string& error) override {
        return check_code(game, "the game's NativeAOT library ", ": the runtime's aot entry names another variant's RID", error);
    }
    // the native key of the variant (ios-arm64, iossimulator-arm64, maccatalyst-arm64), which a runtime without NativeAOT does not name
    std::optional<std::string> native_library_key() const override {
        return std::string(variant() == Variant::Device ? "ios-arm64" : variant() == Variant::Simulator ? "iossimulator-arm64" : "maccatalyst-arm64");
    }
    // player.native_libraries of the variant's RID go with the modules, checked and signed like them
    std::string native_library_folder() const override { return module_folder(); }
    std::string native_library_place() const override { return catalyst() ? "in Contents/Frameworks/" : "in Frameworks/"; }
    bool add_native_library(LayoutFile& library, std::string& error) override {
        return check_code(library, "player.native_libraries: ", ": name a library built for this variant under its runtime identifier", error);
    }

    const StageLibraries* stage_libraries() override { return metal_ ? &libraries_ : nullptr; }

    bool finish_shaders(std::string_view cache, BuildResult& result, std::string& error) override {
        if (!metal_) return true;
        result.shader_report = {{"metal_libraries", Value(static_cast<std::uint64_t>(census_made_.libraries))}, {"metal_compiled", Value(static_cast<std::uint64_t>(census_made_.compiled))}, {"metal_toolchain", Value(toolchain_.identity)}, {"metal_target", Value(toolchain_.target)}};
        if (census_made_.libraries != 0)
            result.report_lines.push_back("  metal: " + std::to_string(census_made_.libraries) + " libraries for " + std::string(ios::variant_sdk(variant())) + " (" + toolchain_.target + "), " + std::to_string(census_made_.compiled) + " compiled by " +
                                          toolchain_.identity + ", the rest from the build's cache; no shader ships as Metal source");
        return sweep_metal_cache(platform::join(std::string(cache), "metal"), census_made_.files, error);
    }

    bool meta_files(std::vector<LayoutFile>& files, std::string& error) override {
        if (catalyst()) {
            LayoutFile icon{"AppIcon.icns", "meta", {}, {}, false};
            if (!app_icon_icns(in_.project, app_, icon.bytes, error)) return false;
            files.push_back(std::move(icon));
            return true;
        }
        std::vector<std::uint32_t> sizes;
        for (const ios::IconFile& i : ios::icon_files()) sizes.push_back(i.pixels);
        std::vector<assets::IconPng> pngs;
        if (!app_icon_pngs(in_.project, app_, sizes, pngs, error)) return false;
        for (std::size_t i = 0; i < pngs.size(); ++i) files.push_back(LayoutFile{std::string(ios::icon_files()[i].name), "meta", {}, std::move(pngs[i].png), false});
        LayoutFile assets{"Assets.car", "meta", {}, {}, false};
        if (!ios::compile_launch_color_catalog(variant(), launch_color_, assets.bytes, error)) return false;
        files.push_back(std::move(assets));
        return true;
    }

    void owned(std::set<std::string>& listed) const override { listed.insert({contents() + "Info.plist", contents() + "PkgInfo"}); }
    bool reserved(std::string_view path) const override { return path.starts_with(app_rel() + "/"); }
    bool keep(std::string_view path) const override { return path.starts_with(contents() + "_CodeSignature/") || path == contents() + "embedded.mobileprovision"; }

    bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error) override {
        const std::string app_dir = platform::join(in_.out, app_rel());
        result.app = app_dir;
        result.executable = catalyst() ? platform::join(app_dir, "Contents/MacOS/" + app_name_) : platform::join(app_dir, app_name_);
        ios::Bundle b{app_, app_name_, bundle_id_, result.build_id, in_.options->sequence, variant(), app_.orientations, storage_plist()};
        std::string plist;
        const std::string pkg = "APPL????";
        if (!ios::info_plist(b, plist_extra_, plist, error)) return false;
        const auto bytes_of = [](const std::string& text) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()); };
        result.report.emplace_back("ios_bundle_id", Value(bundle_id_));
        result.report.emplace_back("ios_variant", Value(ios::variant_sdk(variant())));
        if (!camera_usage_package_.empty()) {
            result.report.emplace_back("ios_camera_usage_package", Value(camera_usage_package_));
            result.report_lines.push_back("  camera usage text (NSCameraUsageDescription) from the package " + camera_usage_package_);
        }
        return write(platform::join(in_.out, contents() + "Info.plist"), bytes_of(plist), false) && write(platform::join(in_.out, contents() + "PkgInfo"), bytes_of(pkg), false);
    }

    // every seal starts from the runtime's and the modules' unsigned bytes
    bool prepare_seal(bool, bool, const std::vector<LayoutFile>& files, const BuildResult&, std::string& error) override {
        const std::string layout = platform::join(in_.out, layout_folder());
        nested_.clear();
        for (const LayoutFile& f : files) {
            if (!f.code_signed) continue;
            const std::string at = platform::normalize(platform::join(layout, f.path));
            // the signing component takes nested code relative to the bundle, whatever form --out has
            if (!f.executable) nested_.push_back(platform::normalize(catalyst() ? "Contents/Resources/" + f.path : f.path));
            std::vector<std::uint8_t> bytes;
            if (!f.kept) continue;
            if ((!f.source.empty() && !platform::read_file(f.source, bytes)) || !platform::write_file(at, f.source.empty() ? f.bytes : bytes) || (f.executable && !platform::set_executable(at))) { error = "cannot write " + at; return false; }
        }
        std::sort(nested_.begin(), nested_.end());
        return true;
    }

    bool seal(bool, bool, BuildResult& result, std::string& stage, std::string& error) override {
        const std::string app_dir = platform::join(in_.out, app_rel());
        const std::string embedded = platform::join(in_.out, contents() + "embedded.mobileprovision");
        std::string entitlements;
        const bool identity = !identity_.hash.empty();
        if (identity) {
            std::vector<std::uint8_t> profile;
            if (!platform::read_file(signing_.profile, profile) || !platform::write_file(embedded, profile)) { error = "cannot copy " + signing_.profile + " to " + embedded; return false; }
            entitlements = platform::join(in_.project, "cache/build/ios/entitlements.plist");
            const std::string text = ios::plist_text(ios::bundle_entitlements(profile_, bundle_id_));
            if (!platform::create_directories(std::string(platform::parent_path(entitlements))) || !platform::write_text(entitlements, text)) { error = "cannot write " + entitlements; return false; }
        } else if (platform::exists(embedded) && !platform::remove_file(embedded)) {
            error = "cannot remove " + embedded;
            return false;
        }
        // the certificate's hash: a name that a renewed certificate shares never makes codesign choose
        const bool development = identity && ios::grants_task_allow(profile_);
        if (!ios::detail::sign_bundle(app_dir, nested_, identity ? std::string_view(identity_.hash) : std::string_view("-"), entitlements, development, error)) return false;
        stage = "sign";
        result.app_signing = identity ? "development" : "adhoc";
        result.report.emplace_back("ios_identity", Value(identity_.name));
        result.report.emplace_back("ios_identity_hash", Value(identity_.hash));
        result.report.emplace_back("ios_profile", Value(profile_.name));
        core::json::Array devices;
        for (const std::string& u : profile_.devices) devices.emplace_back(u);
        result.report.emplace_back("ios_profile_devices", Value(std::move(devices)));
        result.report.emplace_back("ios_profile_all_devices", Value(profile_.all_devices));
        result.report_lines.push_back("  application " + app_dir + ", " + std::string(ios::variant_sdk(variant())) + ", " + bundle_id_ + ", " + (identity ? "signed by " + identity_.name + " (" + identity_.hash + ") with the profile " + profile_.name : std::string("signed ad hoc")) +
                                      ", codesign --verify --deep --strict passes");
        for (const std::string& w : storage_warnings_) result.warnings.push_back(w);
        if (variant() == Variant::Device && !identity)
            result.report_lines.push_back("  this device bundle is signed ad hoc and does not install on a device: build it with --identity and --provisioning-profile (manual 28, \"A device for the first time\")");
        return true;
    }

    bool validate_package(const core::json::Value&, const AppSettings&, const BuildResult& result, std::string& error) const override {
        return validate_apple_bundle_storage(result.app, catalyst(), bundle_id_, storage_, error);
    }

private:
    ios::StoragePlist storage_plist() const {
        ios::StoragePlist sp;
        sp.configured = storage_.apple.configured;
        sp.exclude_cache_from_backup = storage_.apple.exclude_cache_from_backup;
        sp.backup_saves = storage_.apple.backup_saves;
        sp.exclude_from_backup = storage_.apple.exclude_from_backup;
        sp.icloud_container = icloud_container_;
        sp.icloud_document_scope_public = storage_.apple.icloud_document_scope_public;
        sp.icloud_folder_levels = storage_.apple.icloud_folder_levels;
        return sp;
    }
    bool check_code(LayoutFile& f, std::string_view what, std::string_view fix, std::string& error) const {
        std::vector<std::uint8_t> bytes;
        std::uint32_t platform_id = 0;
        std::string minimum;
        if (!platform::read_file(f.source, bytes)) { error = "cannot read " + f.source; return false; }
        if (!ios::macho_build_version(bytes, platform_id, minimum) || platform_id != ios::variant_platform(variant())) {
            error = std::string(what) + f.source + " is built for the Mach-O platform " + std::to_string(platform_id) + ", and " + std::string(variant() == Variant::Device ? "a device" : variant() == Variant::Simulator ? "a simulator" : "a Mac Catalyst") +
                    " bundle loads only code of platform " + std::to_string(ios::variant_platform(variant())) + std::string(fix);
            return false;
        }
        f.code_signed = true;
        return true;
    }
    Variant variant() const { return in_.options != nullptr ? variant_of(*in_.options) : Variant::Device; }
    bool catalyst() const { return variant() == Variant::Catalyst; }
    std::string app_rel() const { return app_name_ + ".app"; }
    // the bundle's own files: at its top on a device and in the simulator, in Contents/ on the Mac
    std::string contents() const { return app_rel() + (catalyst() ? "/Contents/" : "/"); }
    std::string project_name() const {
        Value project;
        std::string text, name;
        core::json::ParseError perr;
        if (platform::read_text(platform::join(in_.project, "project.json"), text) && core::json::parse(text, project, perr)) name = detail::string_or_empty(project, "name");
        return name.empty() ? std::string(platform::file_name(in_.project)) : name;
    }

    ios::detail::Signing signing_;
    ios::Profile profile_;
    ios::Identity identity_;
    std::string bundle_id_, device_;
    bool install_ = false, launch_ = false, metal_ = false;
    AppSettings app_;
    std::string app_name_;
    MetalToolchain toolchain_;
    MetalCount census_made_;
    StageLibraries libraries_;
    std::vector<std::string> nested_;
    std::vector<ios::PlistEntry> plist_extra_;
    std::string camera_usage_package_;  // the package whose ios.usage.camera the bundle carries; empty: the project's or none
    std::array<double, 3> launch_color_{};  // settings.splash background after the overlay, compiled into Assets.car
    StorageSettings storage_;
    std::string icloud_container_;
    std::vector<std::string> storage_warnings_;
};

class IosExporter final : public Exporter {
public:
    std::string_view name() const override { return "ios"; }
    std::string_view display_name() const override { return "iOS"; }
    std::string_view family() const override { return "mobile"; }
    bool server() const override { return false; }
    std::span<const ExporterOption> options() const override { return kOptions; }
    std::string_view library_extension() const override { return ".dylib"; }
    std::string_view symbols_extension() const override { return ".dylib.dSYM"; }
    // on a Mac the census plays on its Metal device within that backend's own limits, the iPad's GPU family
    CensusTraits census(std::string_view host) const override {
        if (host == "macos") return {true, "metal", "", {}};
        CensusTraits t;
        t.refused = "ship as Metal libraries for the iOS SDKs, which only Xcode's metal toolchain compiles, and the bundle is signed by Xcode's codesign: build it on a Mac with Xcode";
        return t;
    }
    bool host_notices() const override { return false; }
    // NativeAOT links the game's library with Xcode's clang against the variant's SDK
    std::string csharp_refused(std::string_view host) const override {
        return host == "macos" ? std::string() : "C# on iOS compiles with NativeAOT against Xcode's iOS SDKs, which run on macOS only: build it on a Mac with Xcode";
    }
    bool csharp_from_engine() const override { return true; }

    // the RID's runtime pack, the SDK by its path and the engine's minimum iOS (manual 22, "iOS")
    bool native_target(const NativeGame& game, const core::json::Value& aot, NativeTarget& out, std::string& error) const override {
        const std::string rid = detail::string_or_empty(aot, "rid");
        const std::string_view sdk = rid == "ios-arm64" ? "iphoneos" : rid == "iossimulator-arm64" ? "iphonesimulator" : rid == "maccatalyst-arm64" ? "macosx" : "";
        if (sdk.empty()) { error = "the runtime at " + game.runtime + " names the RID " + rid + ", none of ios-arm64, iossimulator-arm64 and maccatalyst-arm64"; return false; }
        std::string answers[3];
        const char* asks[3] = {"--show-sdk-path", "--show-sdk-version", "--show-sdk-build-version"};
        for (int i = 0; i < 3; ++i) {
            const std::string args[] = {"--sdk", std::string(sdk), asks[i]};
            ios::detail::ToolRun r;
            if (!ios::detail::run_tool("/usr/bin/xcrun", args, 120, "Xcode's command line tools (xcode-select -p)", r, error)) return false;
            answers[i] = r.output.substr(0, r.output.find('\n'));
            if (r.exit_code != 0 || answers[i].empty()) { error = "xcrun --sdk " + std::string(sdk) + " " + asks[i] + " found no SDK (" + ios::detail::last_line(r.output) + "): install Xcode with the iOS platform"; return false; }
        }
        out.project = "  <PropertyGroup>\n    <UseAppHost>false</UseAppHost>\n  </PropertyGroup>\n";
        out.properties = {"AppleMinOSVersion=" + std::string(ios::kMinimumOs), "SysRoot=" + answers[0]};
        out.key = std::string(sdk) + " " + answers[1] + " " + answers[2] + "\n";
        return true;
    }

    bool check_settings(const AppSettings& s, std::string& error) const override {
        if (!s.ios_ar.empty() && s.ios_ar != "required" && s.ios_ar != "optional") {
            error = "player.ios_ar " + s.ios_ar + " is neither required nor optional";
            return false;
        }
        if (!s.ios_bundle_id.empty() && !ios::valid_bundle_id(s.ios_bundle_id)) {
            if (is_reserved_jage_bundle_id(s.ios_bundle_id)) {
                error = "player.ios.bundle_id " + s.ios_bundle_id + " is reserved for the JAGE engine (io.jage and io.jage.*): set another player.ios.bundle_id";
            } else {
                error = "player.ios.bundle_id " + s.ios_bundle_id + " is no bundle identifier: letters, digits and hyphens in two or more parts joined by periods (de.silentfuture.game)";
            }
            return false;
        }
        return s.orientations.empty() || ios::check_orientations(s.orientations, error);
    }

    std::vector<HostTool> host_tools(const core::json::Value&) const override {
        return {{"Xcode", "", "the metal toolchain compiles the shader pack for the iphoneos, iphonesimulator and Mac Catalyst SDKs (xcrun metal; xcodebuild -downloadComponent MetalToolchain) and actool compiles the launch screen asset catalogue (xcrun actool)"},
                {"codesign and security", "", "sign the bundle ad hoc or with a development identity and its provisioning profile"},
                {"simctl and devicectl", "", "install and start the app in the simulator and on a device (xcrun simctl, xcrun devicectl)"}};
    }

    std::string earlier_layout(std::string_view folder, const platform::FileInfo& entry) const override {
        if (!entry.directory || !entry.name.ends_with(".app")) return {};
        const std::string dir(folder);
        return platform::exists(platform::join(dir, "manifest.json")) ? dir : platform::join(dir, "Contents/Resources");
    }

    bool earlier_packaging(std::string_view earlier, std::string_view out, std::string_view path) const override {
        const std::string app = ios_container(earlier);
        if (app.size() <= out.size()) return false;
        const std::string top = app.substr(out.size() + 1) + (app == platform::normalize(earlier) ? "/" : "/Contents/");
        return path == top + "Info.plist" || path == top + "PkgInfo" || path == top + "embedded.mobileprovision" || path.starts_with(top + "_CodeSignature/");
    }

    bool launches(const BuildOptions& o) const override { return o.platform == name() && (!option_of(o, "install").empty() || !option_of(o, "launch").empty()); }

    bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) const override {
        ios::detail::Deploy d;
        d.variant = variant_of(o);
        d.launch = !option_of(o, "launch").empty();
        d.install = !option_of(o, "install").empty() || (d.launch && d.variant != Variant::Catalyst);
        d.device = d.variant == Variant::Device ? r.device.id : option_of(o, "device");
        d.device_name = r.device.name;
        d.app = r.app;
        d.executable = r.executable;
        d.bundle_id = report_text(r, "ios_bundle_id");
        d.arguments = o.run_arguments;
        d.quiet = json;
        d.echo = o.launch_echo;
        d.profile_name = report_text(r, "ios_profile");
        d.signed_profile = !report_text(r, "ios_identity_hash").empty();
        for (const auto& [k, v] : r.report) {
            if (k == "ios_profile_all_devices" && v.type() == core::json::Type::Bool) d.all_devices = v.as_bool();
            if (k == "ios_profile_devices" && v.type() == core::json::Type::Array) for (const Value& u : v.as_array()) d.profile_devices.push_back(u.as_string());
        }
        if (const std::string t = option_of(o, "launch-timeout"); !t.empty()) d.launch_seconds = std::atoi(t.c_str());
        ios::detail::DeployReport done;
        const bool ok = ios::detail::deploy(d, done, exit_code, error);
        report = {{"device", Value(done.device)}, {"device_name", Value(done.device_name)}, {"installed", Value(done.installed)}, {"launched", Value(done.launched)},
                  {"exit_line", Value(done.exit_line)}, {"exit_code", ok ? Value(exit_code) : Value()}, {"error", Value(ok ? std::string() : error)}};
        return ok;
    }

protected:
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<IosJob>(); }
};

}  // namespace

namespace detail {

const Exporter& ios_exporter() noexcept {
    static const IosExporter exporter;
    return exporter;
}

const LayoutForm kIosForm{&ios_direct, &ios_search, &ios_container, "../Frameworks/", &ios_step, &ios_package_file, &ios_player_layout, true};

}  // namespace detail
}  // namespace jage::build
