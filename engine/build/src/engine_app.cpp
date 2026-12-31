// The engine as one thing to double-click: JAGE.app, or the folder JAGE with JAGE.exe (manual 01, "The engine as one zip").
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "package_internal.hpp"
#include "jage/build/app.hpp"
#include "jage/build/archive_names.hpp"
#include "jage/build/engine_app.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/engine_selection.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/json.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

#if defined(_WIN32)
constexpr std::string_view kStarter = "bin/jage-app.exe";
#else
constexpr std::string_view kStarter = "bin/jage-app";
#endif

// Every file with its mode and every link as a link: the libraries of the .NET folder and the shader compiler are links to each other.
bool copy_engine(const std::string& from, const std::string& to, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::create_directories(to) || !platform::list_directory(from, entries)) { error = "cannot copy " + from + " to " + to; return false; }
    for (const platform::FileInfo& e : entries) {
        const std::string source = platform::join(from, e.name), dest = platform::join(to, e.name);
        std::string target;
        const bool ok = e.link ? platform::read_directory_link(source, target) && platform::create_symlink(target, dest) : e.directory ? copy_engine(source, dest, error) : platform::copy_file(source, dest);
        if (ok) continue;
        if (error.empty()) error = "cannot copy " + source + " to " + dest;
        return false;
    }
    return true;
}

bool make_mac_app(const std::string& root, const std::string& app, const std::string& parts, std::string& error) {
    const std::string contents = platform::join(app, "Contents"), resources = platform::join(contents, "Resources"), starter = platform::join(contents, "MacOS/JAGE");
    AppSettings s;
    s.name = "JAGE";
    s.identifier = "io.jage.engine";
    const core::Version v = core::version();
    s.version = std::to_string(v.major) + "." + std::to_string(v.minor) + "." + std::to_string(v.patch);
    s.category = "public.app-category.developer-tools";
    s.usage = {{"microphone", "JAGE records your voice for the notes and the voice chat you start."}};
    std::vector<std::uint8_t> icon;
    if (!app_icon_icns({}, s, icon, error)) return false;
    if (!platform::create_directories(platform::join(contents, "MacOS")) || !copy_engine(root, platform::join(resources, "engine"), error)) return false;
    // the application's signature takes the place of the engine's own, so its list of parts lies beside the engine and the signed manifest stays out
    const std::string inside = platform::join(resources, "engine");
    for (const std::string_view name : {kArchiveNames.manifest, kArchiveNames.signature}) (void)platform::remove_file(platform::join(inside, name));
    if (!parts.empty() && !platform::write_text(platform::join(resources, kEngineAppParts), parts)) { error = "cannot write the parts of " + app; return false; }
    if (!platform::copy_file(platform::join(root, kStarter), starter) || !platform::set_executable(starter) || !platform::write_file(platform::join(resources, "AppIcon.icns"), icon) ||
        !platform::write_text(platform::join(contents, "Info.plist"), info_plist(s, "JAGE", 1, core::build_commit(), "15.4")) || !platform::write_text(platform::join(contents, "PkgInfo"), "APPL????")) {
        error = "cannot write " + app;
        return false;
    }
    return true;
}

bool make_windows_folder(const std::string& root, const std::string& folder, std::string& error) {
    if (!copy_engine(root, platform::join(folder, "engine"), error)) return false;
    if (!platform::copy_file(platform::join(root, kStarter), platform::join(folder, "JAGE.exe"))) { error = "cannot write " + folder + "/JAGE.exe"; return false; }
    // the package's manifest and signature lie beside the engine they name, as in the package home
    const std::string home(platform::parent_path(root));
    for (const std::string_view name : {kArchiveNames.manifest, kArchiveNames.signature})
        if (const std::string file = platform::join(home, name); platform::exists(file) && !platform::copy_file(file, platform::join(folder, name))) { error = "cannot copy " + file; return false; }
    return true;
}

// The parts of a packaged engine as the application's list, "" for one no package made; a changed or incomplete engine becomes no application.
bool read_parts(const std::string& root, std::string& list, std::string& error) {
    if (!detail::holds_manifest(root) && !detail::holds_manifest(std::string(platform::parent_path(root)))) return true;
    InstalledEngine x;
    std::vector<std::string> mismatches;
    if (!verify_engine_folder(root, {}, x, mismatches, error)) return false;
    if (!mismatches.empty()) { error = root + " is not the engine that was packed: " + mismatches.front() + " differs"; return false; }
    for (const EnginePart& p : engine_parts(x))
        if (!p.installed) { error = "the engine lacks its part " + p.name + ": run jage engine part install " + p.name; return false; }
    core::json::Value v = engine_json(x);
    (void)v.erase("folder");
    list = core::json::write(v) + "\n";
    return true;
}

}  // namespace

bool make_engine_app(std::string_view engine, std::string_view out, std::string& made, std::string& error) {
    const std::string root = platform::normalize(engine), folder = platform::normalize(out);
    const bool mac = core::platform_descriptor::kName == "macos";
    if (!mac && core::platform_descriptor::kName != "windows") { error = "an engine to double-click is made on macOS and on Windows"; return false; }
    if (!platform::exists(platform::join(root, kStarter))) { error = root + " is no installed engine: it has no " + std::string(kStarter); return false; }
    made = platform::join(folder, mac ? "JAGE.app" : "JAGE");
    if ((made + '/').starts_with(root + '/')) { error = "--out lies inside the engine it copies"; return false; }
    if (platform::exists(made)) { error = made + " exists: remove it first"; return false; }
    std::string parts;
    if (!read_parts(root, parts, error)) return false;
    if (mac ? make_mac_app(root, made, parts, error) : make_windows_folder(root, made, error)) return true;
    (void)platform::remove_directory(made);
    return false;
}

}  // namespace jage::build
