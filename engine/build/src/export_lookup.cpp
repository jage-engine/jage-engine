// Export packages as jage build finds them (manual 28, "Export packages"): the installed runtime of a platform verified as at its install, and the
// exporter of a platform, registered or loaded from its installed package. A player that links the builder pulls in this object and no pack, install or feed code.
#include <algorithm>

#include "export_internal.hpp"
#include "exporter_plugin.hpp"
#include "package_internal.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/exporter_plugin.h"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {

using detail::check_installed;
using detail::commit_folder;
using detail::plain_name;
using detail::read_text_bounded;

constexpr std::uint64_t kMaxManifestBytes = std::uint64_t{32} << 20;
constexpr std::uint64_t kMaxSignatureBytes = 512;

std::string_view exporter_platform_of(std::string_view platform) {
    if (find_exporter(platform) != nullptr) return platform;
    if (const std::size_t dash = platform.find('-'); dash != std::string_view::npos) {
        const std::string_view base = platform.substr(0, dash);
        if (base == "android" && android::valid_abi(platform.substr(dash + 1))) return base;
    }
    return platform;
}

}  // namespace

namespace detail {

// an export package installs into this engine: bound to it or in its range, an exporter of the engine or a plug-in of this interface version, this host
bool export_installs_here(const ExportManifest& m, std::string& error) {
    if (m.kind == kKindEditor) { error = "install editor packages with jage edit extension.install"; return false; }
    if (m.kind != kKindExport) { error = "this is an engine package of " + m.system + ": install it with jage engine install"; return false; }
    if (!package_admits_engine(m, error)) return false;
    // the engine's own exporter, or the package's plug-in of this interface version; a package never replaces an exporter of the engine
    const std::string_view ep = exporter_platform_of(m.platform);
    const bool own = find_exporter(ep) != nullptr && !detail::plugin_exporter(ep);
    if (!m.plugins.empty()) {
        if (own) { error = "the export package of " + m.platform + " carries an exporter plug-in, and this jage builds " + m.platform + " itself"; return false; }
        if (m.plugin_interface < JAGE_EXPORTER_PLUGIN_OLDEST || m.plugin_interface > JAGE_EXPORTER_PLUGIN_VERSION) {
            error = "the export package of " + m.platform + " carries an exporter plug-in of interface version " + std::to_string(m.plugin_interface) + ", this jage loads versions " +
                    std::to_string(JAGE_EXPORTER_PLUGIN_OLDEST) + " to " + std::to_string(JAGE_EXPORTER_PLUGIN_VERSION) + ": install the package built for this engine";
            return false;
        }
        if (std::none_of(m.plugins.begin(), m.plugins.end(), [](const auto& p) { return p.first == host_platform(); })) {
            error = "the export package of " + m.platform + " carries no exporter plug-in for " + host_platform();
            return false;
        }
    } else if (!own) {
        error = "this jage has no exporter for " + m.platform + " (it builds for " + exporter_names() + ") and the package carries none";
        return false;
    }
    if (std::find(m.hosts.begin(), m.hosts.end(), host_platform()) == m.hosts.end()) {
        std::string hosts;
        for (const std::string& h : m.hosts) hosts += (hosts.empty() ? "" : ", ") + h;
        error = "the export package of " + m.platform + " builds on " + hosts + "; this machine is " + host_platform();
        return false;
    }
    return true;
}

bool check_installed(const std::string& folder, std::string_view home, InstalledExport& out, std::vector<std::string>& mismatches, bool files, std::string& error) {
    std::string text, sig;
    if (!read_text_bounded(platform::join(folder, std::string(kArchiveNames.manifest)), kMaxManifestBytes, text) || !read_text_bounded(platform::join(folder, std::string(kArchiveNames.signature)), kMaxSignatureBytes, sig)) {
        error = folder + " holds no signed manifest: install the package again";
        return false;
    }
    if (std::string engine; listed_signature(sig, engine)) {
        PlayerList own;
        if (!own_player_list(own, error)) return false;
        const std::string hash = hash_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        const auto row = std::find_if(own.players.begin(), own.players.end(), [&](const ListedPlayer& p) { return p.manifest == hash; });
        if (!read_listed_manifest(text, engine, row != own.players.end() ? &*row : nullptr, out.manifest, out.signing, error)) return false;
    } else if (!detail::read_signed_manifest(text, sig, {}, home, out.manifest, out.signing, error)) {
        return false;
    }
    if (!export_installs_here(out.manifest, error)) return false;
    out.folder = folder;
    out.runtime = platform::join(folder, std::string(kExportRuntimeFolder));
    if (!files) return true;
    std::vector<std::string> components;
    return detail::check_folder_files(out.manifest, folder, {}, false, components, mismatches, error);
}

}  // namespace detail

bool installed_runtime(std::string_view home, std::string_view platform_name, InstalledExport& out, bool& found, std::string& error) {
    out = InstalledExport{};
    const std::string h = detail::package_home(home);
    const std::string folder = platform::join(commit_folder(h), std::string(platform_name));
    found = plain_name(platform_name) && platform_name != kEngineFolder && platform::is_directory(folder);
    if (!found) return false;
    std::vector<std::string> mismatches;
    if (!check_installed(folder, h, out, mismatches, true, error)) { error = "the installed export package of " + std::string(platform_name) + " in " + folder + " is refused: " + error; return false; }
    if (!mismatches.empty()) { error = "the installed export package of " + std::string(platform_name) + " in " + folder + " does not verify: " + detail::summary(mismatches) + "; install it again with jage export install"; return false; }
    return true;
}

const Exporter* exporter_for(std::string_view platform_name, std::string& error) {
    if (const Exporter* e = find_exporter(platform_name)) return e;
    InstalledExport x;
    bool found = false;
    if (!installed_runtime({}, platform_name, x, found, error)) {
        if (!found) error = "--platform is " + exporter_names();
        return nullptr;
    }
    const auto module = std::find_if(x.manifest.plugins.begin(), x.manifest.plugins.end(), [](const auto& p) { return p.first == host_platform(); });
    if (module == x.manifest.plugins.end()) { error = "--platform is " + exporter_names() + "; the installed export package of " + std::string(platform_name) + " carries no exporter for " + host_platform(); return nullptr; }
    return detail::load_exporter_plugin(platform::join(x.folder, module->second), platform_name, error);
}

}  // namespace jage::build
