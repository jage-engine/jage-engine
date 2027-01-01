// The macOS exporter: a client is an application bundle whose Contents/Resources holds the layout, its shaders Metal libraries (manual 28, "The macOS application").
#include <algorithm>

#include "../builtin.hpp"
#include "../desktop_launch.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/macos_seal.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/build/player_key.hpp"
#include "jage/build/storage_checks.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::build {
namespace {

constexpr std::string_view kResources = "/Contents/Resources";
constexpr ExporterOption kOptions[] = {{"sign-identity", "name|sha-1|dry-run", false, core::OptionKind::Value}, {"notarize", ""}, {"notary-profile", "keychain item", false, core::OptionKind::Value}, {"notary-keychain", "keychain file", false, core::OptionKind::Path}, {"entitlements", "plist", false, core::OptionKind::Path}, {"screensaver", ""}, {"launch", "", true}, {"launch-timeout", "seconds", true, core::OptionKind::Value}};

std::string option_of(const BuildOptions& o, std::string_view name) {
    std::string value;
    for (const auto& [k, v] : o.exporter_options) if (k == name) value = v;
    return value;
}

bool macho_source(const std::string& path) {
    platform::MappedFile f;
    return f.open(path) && is_macho(f.bytes());
}

std::string bundle_direct(std::string_view dir) {
    const std::string inside = platform::join(std::string(dir), "Contents/Resources");
    return platform::exists(platform::join(inside, "manifest.json")) ? inside : std::string();
}

std::string bundle_search(std::string_view dir) {
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(std::string(dir), entries))
        for (const platform::FileInfo& e : entries) {
            const std::string resources = platform::join(platform::join(std::string(dir), e.name), "Contents/Resources");
            if (e.directory && e.name.ends_with(".app") && platform::exists(platform::join(resources, "manifest.json"))) return resources;
        }
    return {};
}

bool bundle_step(std::string_view layout) { return !bundle_of_layout(layout).empty(); }

// Every file below `dir` by its path from `dir`, folders left out.
bool tree_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& e : entries) {
        const std::string r = rel.empty() ? e.name : rel + "/" + e.name;
        if (!e.directory) out.push_back(r);
        else if (!tree_files(platform::join(dir, e.name), r, out, error)) return false;
    }
    return true;
}
std::string no_package_file(std::string_view, std::string_view) { return {}; }

std::string bundle_player_layout(std::string_view executable_directory) {
    const std::string dir = platform::normalize(executable_directory);
    if (!dir.ends_with(".app/Contents/MacOS") && !dir.ends_with(".saver/Contents/MacOS")) return {};
    const std::string resources = platform::join(std::string(platform::parent_path(dir)), "Resources");
    return platform::exists(platform::join(resources, "player.json")) ? resources : std::string();
}

constexpr const char* kNoticeFiles[] = {"THIRD_PARTY_NOTICES.txt", "PACKAGE_NOTICES.txt"};

class MacJob final : public ExportJob {
public:
    bool prepare_shaders(bool plays, std::string_view graphics, BuildResult&, std::string& error) override {
        // a Metal client ships its shaders as libraries Apple's toolchain compiles here, for the system its player's Info.plist names
        if (!plays || graphics != "metal") return true;
        std::vector<std::uint8_t> player_bytes;
        const std::string player = platform::join(in_.runtime, "jage-player");
        if (!platform::read_file(player, player_bytes)) { error = "cannot read " + player; return false; }
        MetalSet shipped;
        std::string unread;
        const bool brought = read_metal_set(metal_set_folder(), shipped, &unread);
        // a set of another version or one that does not read answers for no shader, and the build says which file
        if (!unread.empty()) core::emit(core::Severity::Warning, "build", "the Metal libraries the engine brings are not used: " + unread);
        if (!find_metal_toolchain("/usr/bin/xcrun", bundle_minimum_system(player_bytes), toolchain_, error)) {
            if (!brought) {
                if (!unread.empty()) error += "; the Metal libraries the engine brings are not used: " + unread;
                return false;
            }
            toolchain_.missing = std::move(error);
            toolchain_.identity.clear();
            toolchain_.keep_source = in_.options->development;
            error.clear();
        }
        toolchain_.shipped = std::move(shipped);
        metal_ = true;
        libraries_ = metal_stage_libraries(toolchain_, census_made_);
        return true;
    }

    bool check_options(std::string& error) override {
        const BuildOptions& o = *in_.options;
        if (!detail::desktop_check_launch_options(o, "macos", error)) return false;
        // a server build is a plain folder: the seal's variables are not read for it, and its options are refused
        screensaver_ = !option_of(o, "screensaver").empty();
        if (o.server) {
            for (const std::string_view name : {"sign-identity", "notarize", "notary-profile", "notary-keychain", "entitlements", "screensaver"})
                if (!option_of(o, name).empty()) { error = "--" + std::string(name) + " seals an application bundle, and a server build is a plain folder"; return false; }
            return true;
        }
        if (!macos::read_seal_options(option_of(o, "sign-identity"), !option_of(o, "notarize").empty(), option_of(o, "notary-profile"), option_of(o, "entitlements"), seal_, error, option_of(o, "notary-keychain"))) return false;
        identity_ = seal_.identity != codesign::kAdHoc;
        return true;
    }

    bool open(const core::json::Value& settings, const AppSettings& app, std::string& error) override {
        app_ = app;
        bundle_ = !in_.options->server;
        if (bundle_ && !check_apple_version(app.version, error)) return false;
        if (bundle_) {
            storage_warnings_.clear();
            std::string ignored_icloud;
            if (!read_storage_settings(settings, in_.profile_settings, storage_, error)) return false;
            if (!validate_apple_storage_settings("macos", app.identifier, storage_, ignored_icloud, error, &storage_warnings_)) return false;
        }
        app_name_ = app_file_name(app.name);
        if (!identity_) return true;
        entitlement_inputs_.coreclr = in_.options->development && in_.options->coreclr;
        for (const auto& [use, reason] : app.usage) entitlement_inputs_.usage.push_back(use);
        if (!macos::read_entitlement_inputs(settings, entitlement_inputs_, error)) return false;
        // --entitlements replaces the computed keys
        if (!seal_.entitlements.empty()) return macos::read_entitlements_file(seal_.entitlements, entitlements_, error);
        entitlements_ = macos::computed_entitlements(entitlement_inputs_);
        return true;
    }

    std::string native_library_folder() const override { return bundle_ ? "../MacOS" : std::string(); }
    std::string layout_folder() const override { return bundle_ ? app_name_ + ".app" + std::string(kResources) : std::string(); }

    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        if (rel == kSaverProgram) return false;  // the screensaver's program, which only the .saver carries
        const bool exe = rel == "jage-player" || rel == "jage-player.exe";
        const bool code = bundle_ && rel.find('/') == std::string_view::npos && (exe || rel.ends_with(".dylib"));
        f.path = code ? "../MacOS/" + (exe ? app_name_ : std::string(rel)) : exe ? app_program_file(app_.name, "macos") : std::string(rel);
        f.executable = exe;
        // with an identity every Mach-O of the bundle is signed: listed with its bytes before the signature
        f.code_signed = bundle_ && (exe || (identity_ && macho_source(platform::join(in_.runtime, std::string(rel)))));
        return true;
    }

    bool add_code(std::vector<LayoutFile>& files, const std::function<bool(const std::string&, const std::string&)>&, std::string&) override {
        if (bundle_ && identity_)
            for (LayoutFile& f : files) if (f.cls == "code" && !f.source.empty() && macho_source(f.source)) f.code_signed = true;
        return true;
    }
    bool add_native_game(LayoutFile& game, std::string&) override {
        game.code_signed = bundle_ && identity_;
        return true;
    }
    void mark_package_binary(LayoutFile& file) const override {
        if (bundle_ && identity_ && (file.source.empty() ? is_macho(file.bytes) : macho_source(file.source))) file.code_signed = true;
    }
    bool add_native_library(LayoutFile& library, std::string&) override {
        library.code_signed = bundle_ && identity_;
        // a package's libraries reach the computed keys here, the project's too
        if (identity_) entitlement_inputs_.native_libraries.push_back(library.path);
        return true;
    }

    // the splash's stages ship as Metal libraries too; a screensaver build's layout carries its marker
    bool finish_runtime(std::vector<LayoutFile>& files, BuildResult&, std::string& error) override {
        if (screensaver_) files.push_back(screensaver_marker());
        if (!metal_) return true;
        std::vector<std::size_t> splash;
        for (std::size_t i = 0; i < files.size(); ++i)
            if (files[i].path.starts_with("shaders/splash/precompiled/") && files[i].path.ends_with(".metal.bin")) splash.push_back(i);
        if (splash.empty()) return true;
        std::vector<shaders::CompileResult> stages(splash.size());
        std::vector<std::span<const std::uint8_t>> sources;
        std::vector<std::string> names;
        for (std::size_t i = 0; i < splash.size(); ++i) {
            const LayoutFile& f = files[splash[i]];
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(f.source, bytes) || !shaders::read_stage_entry(bytes, stages[i])) { error = "the runtime's splash stage " + f.path + " does not read"; return false; }
            sources.emplace_back(stages[i].code);
            names.push_back(f.path);
        }
        std::vector<std::vector<std::uint8_t>> libraries;
        MetalCount made;
        if (!metal_libraries(toolchain_, sources, names, platform::join(in_.project, "cache/build/shaders-" + in_.options->platform + "/metal"), 0, libraries, made, error)) return false;
        metal_files_ = made.files;
        for (std::size_t i = 0; i < splash.size(); ++i) {
            stages[i].code = std::move(libraries[i]);
            LayoutFile& f = files[splash[i]];
            f.bytes = shaders::stage_entry(stages[i]);
            f.source.clear();
        }
        libraries_made_ += made.libraries;
        brought_ += made.shipped;
        sources_ = std::move(made.sources);
        compiled_ += made.compiled;
        return true;
    }

    const StageLibraries* stage_libraries() override { return metal_ ? &libraries_ : nullptr; }

    // the cache keeps what the last builds used
    bool finish_shaders(std::string_view cache, BuildResult& result, std::string& error) override {
        if (!metal_) return true;
        libraries_made_ += census_made_.libraries;
        brought_ += census_made_.shipped;
        sources_.insert(sources_.end(), census_made_.sources.begin(), census_made_.sources.end());
        if (!sources_.empty())
            result.warnings.push_back(uncompiled_shaders(sources_) + ": this development build ships them as Metal source, which a Mac compiles at the first start; for a finished game " + toolchain_.install);
        compiled_ += census_made_.compiled;
        result.shader_report = {{"metal_libraries", core::json::Value(libraries_made_)}, {"metal_shipped", core::json::Value(brought_)}, {"metal_compiled", core::json::Value(compiled_)}, {"metal_toolchain", core::json::Value(toolchain_.identity)}};
        if (libraries_made_ != 0)
            result.report_lines.push_back("  metal: " + std::to_string(libraries_made_) + " libraries, " + (brought_ != 0 ? std::to_string(brought_) + " the engine's own (" + toolchain_.shipped.identity + "), " : std::string()) +
                                          (toolchain_.identity.empty() ? std::string("no compiler needed") : std::to_string(compiled_) + " compiled by " + toolchain_.identity + ", the rest from the build's cache") + (sources_.empty() ? "; no shader ships as Metal source" : "; " + std::to_string(sources_.size()) + " ship as Metal source"));
        metal_files_.insert(metal_files_.end(), census_made_.files.begin(), census_made_.files.end());
        return sweep_metal_cache(platform::join(std::string(cache), "metal"), metal_files_, error);
    }

    bool meta_files(std::vector<LayoutFile>& files, std::string& error) override {
        if (!bundle_) return true;
        LayoutFile icon{"AppIcon.icns", "meta", {}, {}, false};
        if (!app_icon_icns(in_.project, app_, icon.bytes, error)) return false;
        files.push_back(std::move(icon));
        return true;
    }

    void owned(std::set<std::string>& listed) const override {
        if (!bundle_) return;
        // the notices lie beside the application too, where a player finds them without opening it
        for (const char* name : kNoticeFiles) if (listed.contains(layout_folder() + "/" + name)) listed.insert(name);
        listed.insert({app_rel() + "/Contents/Info.plist", app_rel() + "/Contents/PkgInfo"});
    }
    bool reserved(std::string_view path) const override { return bundle_ && (path.starts_with(app_rel() + "/") || (screensaver_ && path.starts_with(saver_rel() + "/"))); }
    // the signature and the notary's ticket the stapler adds
    bool keep(std::string_view path) const override { return bundle_ && (path.starts_with(app_rel() + "/Contents/_CodeSignature/") || path == app_rel() + "/Contents/CodeResources"); }

    bool finish_layout(BuildResult& result, const WriteChanged& write, std::string& error) override {
        if (!bundle_) return true;
        for (const char* name : kNoticeFiles) {
            const std::string notices = platform::join(platform::join(in_.out, layout_folder()), name);
            std::vector<std::uint8_t> bytes;
            if (!platform::exists(notices)) continue;
            if (!platform::read_file(notices, bytes)) { error = "cannot read " + notices; return false; }
            if (!write(platform::join(in_.out, name), bytes, false)) return false;
        }
        const std::string app_dir = platform::join(in_.out, app_rel());
        result.app = app_dir;
        result.executable = platform::join(app_dir, "Contents/MacOS/" + app_name_);
        std::string minimum;
        if (platform::MappedFile program; program.open(result.executable)) minimum = macho_minimum_system(program.bytes());
        std::string plist = info_plist(app_, app_name_, in_.options->sequence, result.build_id, minimum);
        const std::string pkg = "APPL????";
        for (const std::string& w : storage_warnings_) result.warnings.push_back(w);
        if (storage_.apple.configured)
            plist.insert(plist.rfind("</dict>"), macos_storage_plist_entries(app_, storage_));
        // a bundle sealed with an identity names its entitlements, for the seal on the Mac that holds the certificate
        if (identity_ && seal_.entitlements.empty()) entitlements_ = macos::computed_entitlements(entitlement_inputs_);
        if (identity_) plist.insert(plist.rfind("</dict>"), macos::info_plist_entitlements(entitlements_));
        const auto bytes_of = [](const std::string& text) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()); };
        return write(platform::join(app_dir, "Contents/Info.plist"), bytes_of(plist), false) && write(platform::join(app_dir, "Contents/PkgInfo"), bytes_of(pkg), false);
    }

    // the signature seals Info.plist and every file of Resources: it follows every change of them, from the runtime's unsigned files
    bool prepare_seal(bool rebase, bool changed, const std::vector<LayoutFile>& files, const BuildResult&, std::string& error) override {
        if (!bundle_) return true;
        // an identity's seal follows a change of the identity too, which leaves every file as it was
        sign_ = identity_ || rebase || changed || !platform::exists(platform::join(platform::join(in_.out, app_rel()), "Contents/_CodeSignature/CodeResources"));
        const std::string layout = platform::join(in_.out, layout_folder());
        nested_.clear();
        for (const LayoutFile& f : files) {
            if (!sign_ || !f.code_signed) continue;
            const std::string at = platform::normalize(platform::join(layout, f.path));
            if (!f.executable) nested_.push_back(platform::normalize("Contents/Resources/" + f.path));
            std::vector<std::uint8_t> unsigned_bytes;
            if (!f.kept) continue;
            if ((!f.source.empty() && !platform::read_file(f.source, unsigned_bytes)) || !platform::write_file(at, f.source.empty() ? f.bytes : unsigned_bytes) || (f.executable && !platform::set_executable(at))) { error = "cannot write " + at; return false; }
        }
        macos::inside_out(nested_);
        return true;
    }

    bool seal(bool rebased, bool release, BuildResult& result, std::string& stage, std::string& error) override {
        if (!bundle_) return true;
        const std::string app_dir = platform::join(in_.out, app_rel());
        if (identity_) return seal_with_identity(app_dir, release, result, error) && (!screensaver_ || make_saver(result, error));
        if (screensaver_ && !make_saver(result, error)) return false;
        bool unsigned_bundle = false;
        // a rebase signed the bundle again with its new manifest
        if (!rebased && sign_) {
            std::string skipped;
            if (!sign_app_bundle(app_dir, "-", skipped, error)) return false;
            unsigned_bundle = !skipped.empty();
            if (unsigned_bundle) result.warnings.push_back("the bundle " + app_rel() + " is not code signed: " + skipped);
            else stage = "sign";
        }
        if (!unsigned_bundle && platform::exists(platform::join(app_dir, "Contents/_CodeSignature/CodeResources"))) {
            result.app_signing = "adhoc";
            if (release) result.warnings.push_back("the bundle " + app_rel() + " is signed ad hoc: a Mac other than this one starts it from a download only with a Developer ID signature and a notarization, which this build does not make (--sign-identity, --notarize)");
        }
        result.report.emplace_back("signer", core::json::Value(result.app_signing.empty() ? std::string() : std::string("ad hoc")));
        result.report.emplace_back("team", core::json::Value(""));
        result.report.emplace_back("notarized", core::json::Value(false));
        result.report.emplace_back("stapled", core::json::Value(false));
        if (!result.app.empty()) result.report_lines.push_back("  application " + result.app + ", " + (result.app_signing.empty() ? "not code signed" : "signed ad hoc"));
        return true;
    }

    bool validate_package(const core::json::Value&, const AppSettings&, const BuildResult& result, std::string& error) const override {
        return !bundle_ || validate_apple_bundle_storage(result.app, true, app_.identifier, storage_, error);
    }

private:
    // nested code first, hardened and timestamped, the computed entitlements on the executable alone; then the notary's ticket
    bool seal_with_identity(const std::string& app_dir, bool release, BuildResult& result, std::string& error) {
        // rebased code keeps the code base's signed bytes, which the start's diff applies to byte for byte
        const bool rebuilt = !result.game_patch.empty() || !result.module_patches.empty();
        std::vector<std::string> nested = nested_;
        const std::string own = platform::normalize("Contents/Resources/" + std::string(native_game_file()));
        if (!result.game_patch.empty()) std::erase_if(nested, [&](const std::string& f) { return f == own; });
        if (!result.module_patches.empty()) {
            const std::string layout_prefix = platform::normalize(platform::join(in_.out, layout_folder())) + "/";
            for (const std::string& mp : result.module_patches) {
                std::string rel = platform::normalize(mp);
                if (rel.starts_with(layout_prefix)) rel.erase(0, layout_prefix.size());
                if (rel.ends_with(".patch")) rel.resize(rel.size() - 6);
                std::erase(nested, platform::normalize("Contents/Resources/" + rel));
            }
        }
        sealed_ = nested;
        std::vector<std::pair<std::string, bool>> keys = entitlements_;
        if (rebuilt && seal_.entitlements.empty()) {
            macos::EntitlementInputs inputs = entitlement_inputs_;
            inputs.rebuilt_game = true;
            keys = macos::computed_entitlements(inputs);
        }
        macos::SealReport r;
        if (!macos::seal_bundle(app_dir, nested, keys, seal_, r, error)) return false;
        for (const macos::SealStage& st : r.stages) result.stages.push_back(BuildStage{st.name, st.seconds});
        result.app_signing = r.app_signing;
        core::json::Array carried;
        for (const std::string& k : r.entitlements) carried.emplace_back(k);
        result.report.emplace_back("signer", core::json::Value(r.signer));
        result.report.emplace_back("team", core::json::Value(r.team));
        result.report.emplace_back("notarized", core::json::Value(r.notarized));
        result.report.emplace_back("stapled", core::json::Value(r.stapled));
        result.report.emplace_back("entitlements", core::json::Value(std::move(carried)));
        const bool dry = r.app_signing == "dry-run";
        if (dry && release)
            result.warnings.push_back("the bundle " + app_rel() + " is sealed as a dry run: jage seal with the Developer ID on the signing Mac makes it start from a download (manual 28, \"The macOS application\")");
        if (!dry && !r.notarized && release)
            result.warnings.push_back("the bundle " + app_rel() + " is signed by " + r.signer + " but not notarised: add --notarize");
        result.report_lines.push_back("  application " + result.app + ", " + (dry ? std::string("sealed as a dry run (hardened runtime, ad hoc)") : "signed by " + r.signer) + ", " + std::to_string(r.nested.size()) + " nested Mach-O files first" +
                                      (r.notarized ? ", notarised" : "") + (r.stapled ? " and stapled" : "") + (r.entitlements.empty() ? std::string() : ", " + std::to_string(r.entitlements.size()) + " entitlements"));
        return true;
    }

    // <Name>.saver beside <Name>.app (manual 28, "Screensavers"): the application's files, the screensaver program, a bundle's Info.plist
    bool make_saver(BuildResult& result, std::string& error) {
        const std::string app_dir = platform::join(in_.out, app_rel()), saver_dir = platform::join(in_.out, saver_rel());
        const std::string program = runtime_source(in_.runtime, kSaverProgram, in_.framework);
        if (in_.framework && program == platform::join(in_.runtime, kSaverProgram)) { error = "settings.framework requires a Jage.Framework " + std::string(kSaverProgram) + " in " + in_.runtime; return false; }
        std::vector<std::uint8_t> program_bytes;
        if (!platform::read_file(program, program_bytes)) { error = "the runtime at " + in_.runtime + " has no " + std::string(kSaverProgram) + ": a macOS engine build makes it beside jage-player"; return false; }
        if (platform::exists(saver_dir) && !platform::remove_directory(saver_dir)) { error = "cannot remove the earlier " + saver_dir; return false; }
        std::vector<std::string> files;
        if (!tree_files(app_dir, "", files, error)) return false;
        const std::string executable = "Contents/MacOS/" + app_name_;
        for (const std::string& f : files) {
            if (f == executable || f == "Contents/Info.plist" || f == "Contents/PkgInfo" || f == "Contents/CodeResources" || f.starts_with("Contents/_CodeSignature/")) continue;
            const std::string to = platform::join(saver_dir, f);
            if (!platform::create_directories(platform::parent_path(to)) || !platform::copy_file(platform::join(app_dir, f), to)) { error = "cannot copy " + f + " into " + saver_dir; return false; }
        }
        // the saver trusts the release key its application does
        std::vector<std::uint8_t> application;
        if (!platform::read_file(platform::join(app_dir, executable), application)) { error = "cannot read " + executable + " of " + app_dir; return false; }
        if (!copy_player_key(application, program_bytes, error)) { error = "the screensaver program " + program + " takes no release key: " + error; return false; }
        const std::string program_to = platform::join(saver_dir, executable);
        if (!platform::create_directories(platform::parent_path(program_to)) || !platform::write_file(program_to, program_bytes) || !platform::set_executable(program_to)) { error = "cannot write " + program_to; return false; }
        const std::string plist = info_plist(app_, app_name_, in_.options->sequence, result.build_id, macho_minimum_system(program_bytes), true);
        if (!platform::write_text(platform::join(saver_dir, "Contents/Info.plist"), plist)) { error = "cannot write the Info.plist of " + saver_dir; return false; }
        std::string how = "signed ad hoc";
        if (identity_) {
            // a plug-in carries no entitlements of its own: it runs under its host's
            macos::SealReport r;
            if (!macos::seal_bundle(saver_dir, sealed_, {}, seal_, r, error)) return false;
            how = r.app_signing == "dry-run" ? std::string("sealed as a dry run") : "signed by " + r.signer + (r.notarized ? ", notarised" : "") + (r.stapled ? " and stapled" : "");
        } else {
            std::string skipped;
            if (!sign_app_bundle(saver_dir, "-", skipped, error)) return false;
            if (!skipped.empty()) { how = "not code signed"; result.warnings.push_back("the screensaver " + saver_rel() + " is not code signed: " + skipped); }
        }
        result.report.emplace_back("screensaver", core::json::Value(saver_dir));
        result.report_lines.push_back("  screensaver " + saver_dir + ", " + how);
        return true;
    }

    std::vector<std::string> sealed_;  // the nested code seal_with_identity signed: rebased code keeps its bytes in the saver too
    std::string app_rel() const { return app_name_ + ".app"; }
    std::string saver_rel() const { return app_name_ + ".saver"; }
    AppSettings app_;
    std::string app_name_;
    bool bundle_ = false, metal_ = false, sign_ = false, identity_ = false, screensaver_ = false;
    macos::SealOptions seal_;
    macos::EntitlementInputs entitlement_inputs_;
    std::vector<std::pair<std::string, bool>> entitlements_;
    std::vector<std::string> nested_;
    MetalToolchain toolchain_;
    MetalCount census_made_;
    std::vector<std::string> sources_;  // the shaders a development build ships as Metal source
    std::uint64_t libraries_made_ = 0, brought_ = 0, compiled_ = 0;
    std::vector<std::string> metal_files_;  // the Metal cache files this build used
    StageLibraries libraries_;
    StorageSettings storage_;
    std::vector<std::string> storage_warnings_;
};

class MacExporter final : public Exporter {
public:
    std::string_view name() const override { return "macos"; }
    std::string_view display_name() const override { return "macOS"; }
    std::string_view family() const override { return "desktop"; }
    std::span<const ExporterOption> options() const override { return kOptions; }
    std::string_view library_extension() const override { return ".dylib"; }
    std::string_view symbols_extension() const override { return ".dylib.dSYM"; }
    CensusTraits census(std::string_view host) const override {
        CensusTraits t;
        if (host != name()) t.refused = "ship as Metal libraries, which only Apple's metal toolchain compiles, and it runs on macOS only: build it on a Mac";
        return t;
    }
    std::string csharp_refused(std::string_view host) const override {
        return host == name() ? std::string() : "NativeAOT does not compile between operating systems, and its link needs Apple's linker and the macOS SDK: build it on a Mac";
    }

    std::vector<HostTool> host_tools(const core::json::Value&) const override {
        return {{"Xcode's Metal toolchain", "", "compiles the shader pack's Metal libraries (xcrun metal; xcodebuild -downloadComponent MetalToolchain)"},
                {"codesign", "", "signs the application bundle ad hoc (/usr/bin/codesign)"}};
    }

    std::string earlier_layout(std::string_view folder, const platform::FileInfo& entry) const override {
        return entry.directory && entry.name.ends_with(".app") ? platform::join(std::string(folder), "Contents/Resources") : std::string();
    }

    bool earlier_packaging(std::string_view earlier, std::string_view out, std::string_view path) const override {
        const std::string app_before = bundle_of_layout(earlier);
        if (app_before.size() <= out.size()) return false;
        // the notices beside the application, while they are the copies that build wrote
        for (const char* name : kNoticeFiles) {
            std::vector<std::uint8_t> inside, beside;
            if (path == name) return platform::read_file(platform::join(earlier, name), inside) && platform::read_file(platform::join(out, name), beside) && inside == beside;
        }
        const std::string contents = app_before.substr(out.size() + 1) + "/Contents/";
        return path == contents + "Info.plist" || path == contents + "PkgInfo" || path == contents + "CodeResources" || path.starts_with(contents + "_CodeSignature/");
    }

    // the rebase rewrites what a bundle's signature covers, and only a Mac signs the bundle again
    bool check_rebase(std::string_view layout, std::string& error) const override {
        if (bundle_of_layout(layout).empty() || host_platform() == name()) return true;
        error = "a macOS bundle is changed on a Mac, where codesign signs it again: run jage patch code-base, jage patch runtime or jage build --code-base there";
        return false;
    }

    // a bundle's Info.plist names the build and its signature seals the manifest: both follow
    bool rebased(std::string_view layout, std::string_view build_id, bool seal_follows, std::vector<std::string>& warnings, std::string& error) const override {
        const std::string app = bundle_of_layout(layout);
        return app.empty() || finish_app_bundle(app, build_id, seal_follows, warnings, error);
    }

    bool launches(const BuildOptions& o) const override { return detail::desktop_launches(o); }
    bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) const override {
        return detail::desktop_launch(name(), display_name(), o, r, json, report, exit_code, error);
    }

protected:
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<MacJob>(); }
};

}  // namespace

namespace detail {

const Exporter& macos_exporter() noexcept {
    static const MacExporter exporter;
    return exporter;
}

const LayoutForm kBundleForm{&bundle_direct, &bundle_search, &bundle_of_layout, "../MacOS/", &bundle_step, &no_package_file, &bundle_player_layout, false};

}  // namespace detail
}  // namespace jage::build
