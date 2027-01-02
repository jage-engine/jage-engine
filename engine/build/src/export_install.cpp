// Export packages on the builder's side (manual 28, "Export packages"): a player runtime packed with its exporter plug-in, installed from an archive or a feed
// for this engine's exporters, verified, listed and removed, and every platform's state for this user. jage and the editor link it, a player never.
#include <algorithm>
#include <map>
#include <set>

#include "export_internal.hpp"
#include "exporter_plugin.hpp"
#include "json_members.hpp"
#include "package_internal.hpp"
#include "runtime_files.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/exporter_plugin.h"
#include "jage/build/feed.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build {
namespace {

using core::json::Type;
using core::json::Value;
using detail::check_installed;
using detail::commit_folder;
using detail::export_installs_here;
using detail::executable_file;
using detail::fetch_archive;
using detail::key_for;
using detail::key_path;
using detail::plain_name;
using detail::read_archive;
using detail::remove_aside;
using detail::sweep_leftovers;
using detail::vendor_class;

bool version_below(std::string_view a, std::string_view b) {
    bool valid = false;
    return a.find('+') == std::string_view::npos && b.find('+') == std::string_view::npos && compare_engine_versions(a, b, valid) < 0 && valid;
}

bool check_archive(std::vector<std::uint8_t> bytes, std::string_view archive, std::string_view key_file, std::string_view home, std::shared_ptr<ZipTree>& tree, InstalledExport& out,
                   std::vector<std::string>& mismatches, std::string& error) {
    PlayerList own;
    if (!own_player_list(own, error) || !detail::open_package_bytes(std::move(bytes), archive, key_file, home, tree, out.manifest, out.signing, mismatches, error, &own)) return false;
    return export_installs_here(out.manifest, error);
}

// a plug-in's descriptor: its platform's names and tools, the interface it implements, a module per host system beside the descriptor
bool read_descriptor(const std::string& path, ExportManifest& m, std::vector<detail::PackageSource>& sources, std::string& error) {
    Value v;
    if (!detail::read_json_file(path, v, error)) return false;
    const std::string where = "the exporter descriptor " + path;
    std::string format, platform_name;
    std::int64_t interface_version = 0;
    const Value* modules = v.find("modules");
    const Value* tools = nullptr;
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::int_member(v, "interface", where, interface_version, error) ||
        !detail::string_member(v, "platform", where, platform_name, error) || !detail::string_member(v, "display_name", where, m.display_name, error) ||
        !detail::string_member(v, "family", where, m.family, error) || !detail::array_member(v, "tools", where, tools, error))
        return false;
    if (format != kExporterDescriptorFormat) { error = where + " is no " + std::string(kExporterDescriptorFormat); return false; }
    if (interface_version < JAGE_EXPORTER_PLUGIN_OLDEST || interface_version > JAGE_EXPORTER_PLUGIN_VERSION) {
        error = where + " names interface version " + std::to_string(interface_version) + ", this jage packs versions " + std::to_string(JAGE_EXPORTER_PLUGIN_OLDEST) + " to " +
                std::to_string(JAGE_EXPORTER_PLUGIN_VERSION);
        return false;
    }
    if (platform_name != m.platform) { error = where + " is of " + platform_name + ", the runtime of " + m.platform; return false; }
    if (modules == nullptr || modules->type() != Type::Object || modules->as_object().empty()) { error = where + " names no module"; return false; }
    for (const auto& [host, file] : modules->as_object()) {
        const Exporter* e = find_exporter(host);
        if (e == nullptr || e->family() != "desktop") { error = where + " names a module for " + host + ", no desktop system of this engine"; return false; }
        const std::string source = platform::join(std::string(platform::parent_path(path)), file.as_string());
        const std::string name(platform::file_name(file.as_string()));
        if (file.type() != Type::String || name.empty() || !platform::exists(source) || platform::is_directory(source)) { error = where + " names the module " + file.as_string() + " of " + host + ", which is no file"; return false; }
        const std::string packed = std::string(kExportPluginFolder) + "/" + host + "/" + name;
        m.plugins.emplace_back(host, packed);
        sources.push_back(detail::PackageSource{packed, source, {}, executable_file(source)});
    }
    std::sort(m.plugins.begin(), m.plugins.end());
    m.plugin_interface = static_cast<std::uint32_t>(interface_version);
    for (std::size_t i = 0; i < tools->as_array().size(); ++i) {
        const Value& t = tools->as_array()[i];
        const std::string at = where + " tools " + std::to_string(i);
        HostTool tool;
        if (!detail::object_at(t, at, error) || !detail::string_member(t, "name", at, tool.name, error) || !detail::string_member(t, "version", at, tool.version, error) ||
            !detail::string_member(t, "purpose", at, tool.purpose, error))
            return false;
        m.tools.push_back(std::move(tool));
    }
    return true;
}

}  // namespace

bool pack_export(const ExportPackOptions& o, ExportPackResult& out, std::string& error) {
    out = ExportPackResult{};
    if (o.out.empty() == o.feed.empty()) { error = "an export package goes to --out <file> or into --feed <folder>, one of them"; return false; }
    if (!valid_access_class(o.access, error)) return false;
    const std::string runtime = platform::normalize_as_used(o.runtime);
    Value rt;
    if (!detail::read_json_file(platform::join(runtime, "runtime.json"), rt, error)) { error = "no player runtime at " + runtime + " (" + error + ")"; return false; }
    ExportManifest& m = out.manifest;
    m.kind = std::string(kKindExport);
    const std::string base_platform = detail::string_or_empty(rt, "platform");
    const std::string rt_abi = detail::string_or_empty(rt, "abi");
    if (!rt_abi.empty() && !plain_name(rt_abi)) { error = "the runtime at " + runtime + " has invalid abi '" + rt_abi + "'"; return false; }
    m.platform = rt_abi.empty() ? base_platform : base_platform + "-" + rt_abi;
    m.graphics = detail::string_or_empty(rt, "graphics");
    m.engine_commit = detail::string_or_empty(rt, "commit");
    if (m.engine_commit.empty()) m.engine_commit = "unknown";
    m.modules = detail::identity_modules(rt);
    const Exporter* exporter = find_exporter(base_platform);
    std::vector<detail::PackageSource> sources;
    if (!o.exporter.empty()) {
        if (exporter != nullptr && !detail::plugin_exporter(base_platform)) { error = "this jage builds " + base_platform + " itself: a package carries an exporter plug-in only for a platform the engine does not build"; return false; }
        if (!read_descriptor(o.exporter, m, sources, error)) return false;
    } else if (exporter == nullptr) {
        error = "the runtime at " + runtime + " is for " + (base_platform.empty() ? std::string("no platform") : base_platform) + ", which no exporter of this jage builds (" + exporter_names() + "): name its plug-in with --exporter";
        return false;
    } else {
        m.display_name = std::string(exporter->display_name());
        m.family = std::string(exporter->family());
    }
    m.access = o.access;
    m.engine_version = o.engine_version.empty() ? engine_version_name() : o.engine_version;
    if (o.compatible.empty()) {
        // bound to the commit its runtime was built from: no other engine installs it
        if (engine_commit_unknown(m.engine_commit) || !plain_name(m.engine_commit)) {
            error = "the runtime at " + runtime + " names no engine commit (built outside a checkout): a package is bound to its engine's commit, or states a range with --compatible <from>..<below>";
            return false;
        }
    } else if (!engine_modules_part(m.engine_commit).empty()) {
        error = "the runtime at " + runtime + " is of the engine " + m.engine_commit + ", which has engine modules: its package is bound to that engine and states no range, pack it without --compatible";
        return false;
    } else {
        const std::size_t dots = o.compatible.find("..");
        if (dots == std::string::npos || !version_below(std::string_view(o.compatible).substr(0, dots), std::string_view(o.compatible).substr(dots + 2))) {
            error = "--compatible takes <from>..<below>, two engine versions with the first below the second";
            return false;
        }
        m.compatible_from = o.compatible.substr(0, dots);
        m.compatible_below = o.compatible.substr(dots + 2);
        if (!plain_name(m.engine_commit)) m.engine_commit = "unknown";
    }
    // the systems whose jage builds with it: given, else every desktop system whose census makes its shaders (any, for a player that draws nothing); a plug-in's: those it has a module for
    for (const Exporter* e : exporters()) {
        if (e->family() != "desktop") continue;
        const bool named = std::find(o.hosts.begin(), o.hosts.end(), e->name()) != o.hosts.end();
        const bool module = std::any_of(m.plugins.begin(), m.plugins.end(), [&](const auto& pl) { return pl.first == e->name(); });
        const bool builds = o.exporter.empty() ? m.graphics == "none" || exporter->census(e->name()).refused.empty() : module;
        if (o.hosts.empty() ? builds : named && (o.exporter.empty() || module)) m.hosts.emplace_back(e->name());
    }
    for (const std::string& h : o.hosts)
        if (std::find(m.hosts.begin(), m.hosts.end(), h) == m.hosts.end()) { error = "--host " + h + (o.exporter.empty() ? " is no desktop system of this engine" : " has no module in the exporter descriptor"); return false; }
    if (m.hosts.empty()) { error = "no desktop system builds " + m.display_name + " clients with this runtime"; return false; }
    if (o.exporter.empty()) m.tools = exporter->host_tools(rt);
    SigningKey key;
    std::string in_place_of_signature;
    if (!o.listed.empty()) {
        if (!o.feed.empty() || o.access != "public" || !o.compatible.empty() || !o.engine_version.empty() || o.address.empty()) {
            error = "a player for this engine's list is of class public, states no range, goes to --out <file> and needs --address <the folder its release is loaded from>";
            return false;
        }
        if (m.engine_commit != engine_commit_name()) { error = "the runtime at " + runtime + " is of engine commit " + m.engine_commit + ", and this engine is " + engine_full_name() + ": its list names its own players alone"; return false; }
        in_place_of_signature = detail::listed_signature_text();
        out.signing = kSigningListed;
    } else if (!detail::package_signing_key(o.access, o.signing_key, key, out.signing, error)) return false;
    // the files: the runtime folder below runtime/ and the plug-in's modules, in byte order of the whole path, which a folder walk does not give
    std::vector<std::string> rels;
    if (!detail::walk_files(runtime, false, rels, error)) return false;
    std::vector<std::pair<std::string, std::string>> files;
    // the fonts stay the engine's; the .NET runtime goes along, for a server built on another system
    const Value* engine_files = rt.find("engine_files");
    const bool engine_fonts = engine_files != nullptr && engine_files->type() == Type::Array && std::ranges::any_of(engine_files->as_array(), [](const Value& v) { return v.type() == Type::String && v.as_string() == "fonts"; });
    for (const std::string& rel : rels)
        if (!(engine_fonts && rel.starts_with("fonts/"))) files.emplace_back(rel, platform::join(runtime, rel));
    if (base_platform == host_platform() && detail::from_engine(runtime, rt, "dotnet") && !detail::add_engine_dotnet(files, error)) return false;
    // a runtime with its system's C library is linked against on another host too, which needs that system's NativeAOT pack too
    if (base_platform == host_platform() && platform::exists(platform::join(runtime, "sysroot/version.txt")) && !platform::is_directory(platform::join(runtime, "nuget")) &&
        !detail::add_engine_native_pack(rt, files, error)) return false;
    for (const auto& [rel, file] : files) {
        sources.push_back(detail::PackageSource{std::string(kExportRuntimeFolder) + "/" + rel, file, {}, executable_file(file)});
    }
    const std::string name = detail::feed_file_name(m);
    const std::string archive = o.feed.empty() ? platform::normalize_as_used(o.out) : platform::join(platform::normalize_as_used(o.feed), name);
    if (!o.feed.empty() && !detail::check_feed_class(platform::normalize_as_used(o.feed), m.access, key, error)) return false;
    if (!detail::write_package(m, std::move(sources), key, archive, out, error, in_place_of_signature)) return false;
    if (!o.listed.empty())
        return add_to_player_list(platform::normalize_as_used(o.listed), ListedPlayer{m.platform, base_platform, rt_abi, m.display_name, std::string(platform::file_name(archive)), out.sha256, out.manifest_sha256, out.size}, o.address, error);
    if (o.feed.empty()) return true;
    FeedEntry added;
    out.pruned = FeedPruned{};
    return detail::feed_put(platform::normalize_as_used(o.feed), name, m, {}, out.size, out.sha256, o.keep, o.keep_commits, key, added, out.pruned, error);
}

bool verify_export_archive(std::string_view archive, std::string_view key_file, std::string_view home, InstalledExport& out, std::vector<std::string>& mismatches, std::string& error) {
    out = InstalledExport{};
    mismatches.clear();
    std::vector<std::uint8_t> bytes;
    if (!read_archive(archive, bytes, error)) return false;
    std::shared_ptr<ZipTree> tree;
    return check_archive(std::move(bytes), archive, key_file, detail::package_home(home), tree, out, mismatches, error);
}

bool install_export(const ExportInstallOptions& o, InstalledExport& out, std::string& error) {
    out = InstalledExport{};
    if (!detail::check_running_engine(error)) return false;
    const std::string home = detail::package_home(o.home);
    if (!detail::private_home(home, error)) return false;
    std::string archive = platform::normalize_as_used(o.from), feed_class;
    std::vector<std::uint8_t> bytes;
    if (platform::is_directory(archive)) {
        // a folder feed: its index verified and no older than one read before, then the package of the platform bound to this engine's commit, else the newest whose range holds it
        if (o.platform.empty()) { error = "a folder feed installs a platform: jage export install <platform> --from " + archive; return false; }
        FeedIndex index;
        if (!read_feed_index(archive, o.key_file, home, index, error) || !check_feed_generation(home, feed_location(archive), index, true, error)) return false;
        const std::vector<FeedEntry>& feed = index.packages;
        const FeedEntry* pick = choose_export(feed, o.platform);
        if (pick == nullptr) {
            std::string has;
            for (const FeedEntry& e : feed)
                if (e.kind == kKindExport && e.platform == o.platform) has += (has.empty() ? " (it has " : ", ") + e.file;
            error = "the feed " + archive + " has no package of " + o.platform + " for engine " + engine_full_name() + (has.empty() ? std::string() : has + ")");
            return false;
        }
        // the bytes whose hash the index names are the ones installed, never the file read again
        if (!detail::feed_archive(archive, *pick, archive, bytes, error)) return false;
        feed_class = index.access;
    } else if (!o.platform.empty()) {
        error = "an archive names its platform itself: jage export install --from <archive>, without a platform";
        return false;
    } else if (!read_archive(archive, bytes, error)) {
        return false;
    }
    std::shared_ptr<ZipTree> tree;
    std::vector<std::string> mismatches;
    if (!check_archive(std::move(bytes), archive, o.key_file, home, tree, out, mismatches, error)) return false;
    if (!mismatches.empty()) { error = archive + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
    if (!feed_class.empty() && (out.manifest.access != feed_class || out.manifest.platform != o.platform)) {
        error = archive + " is the package of " + out.manifest.platform + " of class " + out.manifest.access + ", listed for " + o.platform + " in the feed of class " + feed_class + ": refused";
        return false;
    }
    // the vendor key kept before the package stands where a build looks, only the key of the package's own class; a failed install puts the earlier key back
    std::string kept, earlier;
    bool had_key = false;
    if (!o.key_file.empty()) {
        ExportKey key;
        if (!read_export_key_file(o.key_file, key, error)) return false;
        if (key.access == out.manifest.access) {
            kept = key_path(home, key.access);
            had_key = platform::read_text(kept, earlier);
            if (!platform::create_directories(std::string(platform::parent_path(kept))) || !platform::write_text(kept, write_export_key_file(key))) { error = "cannot keep the key in " + kept; return false; }
        }
    }
    // written beside the package's folder, then put in its place
    const std::string base = commit_folder(home);
    const std::string dest = platform::join(base, out.manifest.platform);
    const std::string partial = platform::join(base, "." + out.manifest.platform + ".partial-" + std::to_string(platform::current_process_id()));
    if (!detail::extract_package(*tree, archive, out.manifest, {}, {}, partial, dest, error)) {
        if (!kept.empty()) (void)(had_key ? platform::write_text(kept, earlier) : platform::remove_file(kept));
        return false;
    }
    out.folder = dest;
    out.runtime = platform::join(dest, std::string(kExportRuntimeFolder));
    return true;
}

bool verify_export(std::string_view home, std::string_view platform_name, InstalledExport& out, std::vector<std::string>& mismatches, std::string& error) {
    out = InstalledExport{};
    mismatches.clear();
    const std::string h = detail::package_home(home);
    const std::string folder = platform::join(commit_folder(h), std::string(platform_name));
    if (!plain_name(platform_name) || platform_name == kEngineFolder || platform_name == "extensions" || !platform::is_directory(folder)) {
        error = "no export package of " + std::string(platform_name) + " is installed for engine " + engine_full_name() + " in " + h;
        return false;
    }
    return check_installed(folder, h, out, mismatches, true, error);
}

bool list_exports(std::string_view home, std::vector<InstalledExport>& out, std::vector<std::string>& problems, std::string& error) {
    out.clear();
    problems.clear();
    const std::string h = detail::package_home(home);
    const std::string base = commit_folder(h);
    std::vector<platform::FileInfo> entries;
    if (!platform::is_directory(base)) return true;
    if (!platform::list_directory(base, entries)) { error = "cannot list " + base; return false; }
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.name.starts_with(".") || e.name == kEngineFolder || e.name == "extensions") continue;
        InstalledExport x;
        std::vector<std::string> unused;
        std::string why;
        if (check_installed(platform::join(base, e.name), h, x, unused, false, why)) out.push_back(std::move(x));
        else problems.push_back(e.name + ": " + why);
    }
    return true;
}

bool remove_export(std::string_view home, std::string_view platform_name, std::string& error) {
    std::string removed;
    return remove_export(home, platform_name, removed, error);
}

bool remove_export(std::string_view home, std::string_view platform_name, std::string& removed, std::string& error) {
    const std::string h = detail::package_home(home);
    const std::string folder = platform::join(commit_folder(h), std::string(platform_name));
    if (plain_name(platform_name) && platform_name != kEngineFolder) sweep_leftovers(folder);
    if (!plain_name(platform_name) || platform_name == kEngineFolder || platform_name == "extensions" || !(platform::is_directory(folder) || platform::is_link(folder))) {
        error = "no export package of " + std::string(platform_name) + " is installed for engine " + engine_full_name() + " in " + h;
        return false;
    }
    if (!remove_aside(folder, error)) return false;
    removed = folder;
    return true;
}

bool remove_export_key(std::string_view home, std::string_view access, std::string& error) {
    if (!vendor_class(access) || !valid_access_class(access, error)) { error = "--key takes a vendor class, nda:<vendor>: the engine's own keys are part of it"; return false; }
    const std::string path = key_path(detail::package_home(home), access);
    if (!platform::exists(path)) { error = "no key of " + std::string(access) + " is kept in " + path; return false; }
    if (!platform::remove_file(path)) { error = "cannot remove " + path; return false; }
    return true;
}

bool install_export_from_feed(std::string_view home, const FeedSource& source, std::string_view platform_name, std::span<const std::string> key_files, InstalledExport& out,
                              std::string& error, bool* passed_over, ProgressSink* progress) {
    out = InstalledExport{};
    if (passed_over != nullptr) *passed_over = false;
    std::vector<std::string> bad;
    if (!check_key_files(key_files, bad)) { error = bad.front(); return false; }
    // what the feed offers, verified; a feed that cannot be reached or offers nothing of the platform is passed over, a refusal of its index or package never is
    FeedView view;
    bool unreachable = false;
    if (!read_feed_view(home, source, key_files, view, error, is_feed_url(source.location), &unreachable)) {
        if (passed_over != nullptr) *passed_over = unreachable;
        return false;
    }
    // a vendor class whose index the kept key refuses is a refusal: no other class or feed stands in for it
    if (!view.key_refused.empty()) {
        error = "the feed " + source.location + ", class " + view.key_refused.front().first + ": " + view.key_refused.front().second + " (a new key of the vendor: give its key file)";
        return false;
    }
    const FeedEntry* pick = nullptr;
    std::string access;
    for (const FeedIndex& c : view.classes)
        if ((pick = choose_export(c.packages, platform_name)) != nullptr) { access = c.access; break; }
    if (pick == nullptr) {
        if (passed_over != nullptr) *passed_over = true;
        error = "the feed " + source.location + " offers this account no package of " + std::string(platform_name) + " for engine " + engine_full_name();
        if (!view.needs_key.empty()) error += " (it holds the vendor class " + view.needs_key.front() + ", whose key file is not given)";
        return false;
    }
    if (!is_feed_url(source.location)) {
        ExportInstallOptions o;
        o.from = source.location;
        o.platform = std::string(platform_name);
        o.key_file = key_for(key_files, access);
        o.home = std::string(home);
        if (!report_progress(progress, "install " + pick->file, 0, 0, error)) return false;
        return install_export(o, out, error);
    }
    detail::Download download;
    if (!fetch_archive(home, source, *pick, download, error, progress)) return false;
    if (!report_progress(progress, "verify " + pick->file, 0, 0, error)) return false;
    // the package's own signature and class before anything is unpacked
    InstalledExport checked;
    std::vector<std::string> mismatches;
    const std::string key = key_for(key_files, access);
    if (!verify_export_archive(download.file, key, home, checked, mismatches, error)) { error = pick->file + ": " + error; return false; }
    if (checked.manifest.access != access || checked.manifest.platform != platform_name) {
        error = pick->file + " is the package of " + checked.manifest.platform + " of class " + checked.manifest.access + ", listed for " + std::string(platform_name) + " in the index of class " + access + ": refused";
        return false;
    }
    ExportInstallOptions o;
    o.from = download.file;
    o.key_file = key;
    o.home = std::string(home);
    if (!report_progress(progress, "install " + pick->file, 0, 0, error)) return false;
    return install_export(o, out, error);
}

bool install_export_from_sources(std::string_view home, std::span<const FeedSource> sources, std::string_view platform, std::span<const std::string> key_files, InstalledExport& out, std::string& feed,
                                 std::string& error, ProgressSink* progress) {
    feed.clear();
    if (sources.empty()) { error = "no feed is configured: jage export feeds add <name> <folder or URL>"; return false; }
    std::string tried;
    for (const FeedSource& s : sources) {
        std::string why;
        bool passed_over = false;
        const std::string name = s.name.empty() ? s.location : s.name;
        if (install_export_from_feed(home, s, platform, key_files, out, why, &passed_over, progress)) { feed = name; return true; }
        tried += (tried.empty() ? "" : "; ") + name + ": " + why;
        // a feed that refuses stops the install: the next feed never stands in for a changed one
        if (!passed_over) { error = "a feed refused, and no other is asked: " + tried; return false; }
    }
    error = "no feed installs " + std::string(platform) + ": " + tried;
    return false;
}

bool install_export_from_feeds(std::string_view home, std::string_view platform, std::span<const std::string> key_files, InstalledExport& out, std::string& error, ProgressSink* progress) {
    std::vector<FeedSource> sources;
    if (!read_feed_sources(home, sources, error)) return false;
    if (sources.empty()) { error = "no feed is configured: jage export feeds add <name> <folder or URL>, or install --from <archive, folder or URL>"; return false; }
    std::string feed;
    return install_export_from_sources(home, sources, platform, key_files, out, feed, error, progress);
}

bool platform_states(std::string_view home, const std::vector<FeedSource>& sources, std::span<const std::string> key_files, std::vector<PlatformState>& out,
                     std::vector<std::string>& problems, std::string& error, std::span<const std::string> abis) {
    out.clear();
    problems.clear();
    (void)check_key_files(key_files, problems);
    std::map<std::string, PlatformState> rows;
    const auto row = [&](const std::string& name) -> PlatformState& {
        PlatformState& r = rows[name];
        if (r.platform.empty()) { r.platform = name; r.state = "not-offered"; }
        return r;
    };
    for (const Exporter* e : exporters()) row(std::string(e->name())).display_name = std::string(e->display_name());
    std::vector<InstalledExport> installed;
    std::vector<std::string> refused;
    if (!list_exports(home, installed, refused, error)) return false;
    for (const std::string& r : refused) problems.push_back("installed package refused: " + r);
    // the engine's own runtimes count as installed, as jage build takes them first
    for (auto& [name, r] : rows) {
        std::string runtime, ignored;
        if (find_runtime(engine_root_directory(), name, runtime, ignored) || (name == "android" && find_runtime(engine_root_directory(), name, {}, "arm64-v8a", runtime, ignored))) { r.state = "installed"; r.detail = "the engine's own runtime"; }
    }
    for (const InstalledExport& x : installed) {
        PlatformState& r = row(x.manifest.platform);
        if (r.display_name.empty()) r.display_name = x.manifest.display_name;
        r.state = "installed";
        r.access = x.manifest.access;
        r.detail = x.folder;
    }
    // what the release of this engine holds needs no feed
    PlayerList own;
    if (std::string why; !own_player_list(own, why)) problems.push_back(why);
    const std::vector<std::string> usual = abis.empty() ? android::project_abis({}) : std::vector<std::string>{};
    const std::span<const std::string> wanted = abis.empty() ? std::span<const std::string>(usual) : abis;
    std::set<std::string> offered;
    for (const ListedPlayer& p : own.players) offered.insert(p.platform);
    for (const std::string& name : offered) {
        // one row for a platform with several ABIs: installed when the project finds each of its players
        PlatformState& r = row(name);
        const std::vector<const ListedPlayer*> players = listed_players(own, name, wanted);
        if (r.state == "installed" || players.empty()) continue;
        r.state = "installed";
        r.access = "public";
        for (const ListedPlayer* p : players) {
            if (r.display_name.empty()) r.display_name = p->display_name;
            if (const auto there = rows.find(p->name); p->name != name && there != rows.end() && there->second.state == "installed") { r.detail = there->second.detail; continue; }
            if (!r.listed) r.file = p->file;
            r.state = "available";
            r.feed = "the release of JAGE " + own.version;
            r.size += p->size;
            r.listed = true;
        }
        if (r.listed) r.detail.clear();
    }
    std::vector<PlatformState> class_rows;
    for (const FeedSource& s : sources) {
        FeedView view;
        std::string why;
        if (!read_feed_view(home, s, key_files, view, why)) { problems.push_back("feed " + (s.name.empty() ? s.location : s.name) + ": " + why); continue; }
        for (const FeedIndex& c : view.classes) {
            std::set<std::string> platforms;
            for (const FeedEntry& e : c.packages) if (e.kind == kKindExport) platforms.insert(e.platform);
            for (const std::string& p : platforms) {
                const FeedEntry* pick = choose_export(c.packages, p);
                if (pick == nullptr) continue;
                PlatformState& r = row(p);
                if (r.state == "installed" || r.state == "available") continue;
                r.state = "available";
                r.access = c.access;
                r.feed = s.name.empty() ? s.location : s.name;
                r.file = pick->file;
                r.size = pick->size;
                r.detail.clear();
            }
        }
        for (const std::string& p : view.licensed_platforms) {
            PlatformState& r = row(p);
            if (r.state != "not-offered") continue;
            r.state = "needs-licence";
            r.access = "licensed";
            r.feed = s.name.empty() ? s.location : s.name;
            const auto sized = std::find_if(view.licensed_sizes.begin(), view.licensed_sizes.end(), [&](const auto& o) { return o.first == p; });
            r.size = sized != view.licensed_sizes.end() ? sized->second : 0;
        }
        for (const std::string& c : view.needs_key) class_rows.push_back(PlatformState{{}, {}, "needs-key", c, s.name.empty() ? s.location : s.name, {}, "install the key file that came with the entitlement", 0});
        for (const auto& [cls, reason] : view.key_refused) {
            problems.push_back("feed " + (s.name.empty() ? s.location : s.name) + ", class " + cls + ": " + reason);
            class_rows.push_back(PlatformState{{}, {}, "needs-key", cls, s.name.empty() ? s.location : s.name, {}, "the kept key no longer verifies this class's index: give the vendor's new key file", 0});
        }
    }
    for (auto& [name, r] : rows) out.push_back(std::move(r));
    out.insert(out.end(), class_rows.begin(), class_rows.end());
    return true;
}

}  // namespace jage::build
