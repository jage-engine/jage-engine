// source: own, manual 28 "Editor packages"
#include "jage/build/editor_packages.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/confine.hpp"
#include "package_internal.hpp"

namespace jage::build {
namespace {
constexpr std::string_view kAssembly = "tools.dll";
constexpr std::uint64_t kMaxAssembly = 64ULL << 20;
using Bytes = std::vector<std::uint8_t>;

std::string base() { return platform::join(detail::commit_folder(export_home()), "extensions"); }

bool valid_name(const std::string& name) {
    std::string folded, why;
    return detail::plain_name(name) && name != kEngineFolder && name.front() >= 'a' && name.front() <= 'z' &&
           platform::fold_relative(name, folded, why, platform::FolderItself::Refused, platform::PathForm::Windows);
}

bool valid_version(const std::string& version) {
    std::string normalized;
    return version.size() <= 48 && assets::parse_package_version(version, normalized) && version == normalized;
}

bool check_code(const Bytes& bytes, std::string& error) {
    AssemblyImports imports;
    if (!read_assembly_imports(bytes, imports) || !imports.uses_editor) {
        error = "pack a managed assembly that references Jage.Editor";
        return false;
    }
    for (const auto& ref : imports.references) {
        static constexpr std::string_view allowed[] = {
            "Jage.Editor", "Jage.Runtime",
#include "dotnet_references.inc"
        };
        if (std::ranges::find(allowed, ref) != std::end(allowed)) continue;
        error = "editor package references " + ref + ". Use only Jage.Editor, Jage.Runtime and .NET. Put game-specific tools in editor/.";
        return false;
    }
    return true;
}

bool check(const ExportManifest& m, const std::string& name, const std::string& version, std::string& error) {
    if (m.kind != kKindEditor || m.platform != name || !valid_version(m.editor_version) || m.engine_commit != engine_commit_name() ||
        m.files.size() != 1 || m.files.front().path != kAssembly || m.files.front().size > kMaxAssembly || m.files.front().executable ||
        !m.compatible_from.empty() || !m.plugins.empty()) {
        error = "expected an editor package of " + name + " with tools.dll for " + engine_full_name();
        return false;
    }
    if (!version.empty() && version != m.editor_version) {
        error = name + " needs " + version + ", found " + m.editor_version;
        return false;
    }
    return true;
}

bool fetch(const EditorPackageChange& c, Bytes& bytes, std::string& archive, std::string& location, FeedIndex& chosen, std::string& error) {
    const auto home = export_home();
    std::vector<FeedSource> sources;
    if (!read_feed_sources(home, sources, error)) return false;
    FeedSource selected;
    FeedEntry entry;
    std::string problems;
    for (const auto& source : sources) {
        if (!c.feed.empty() && source.name != c.feed) continue;
        FeedView view;
        std::string why;
        if (!read_feed_view(home, source, {}, view, why, false, nullptr, true)) { problems += " " + why; continue; }
        for (const auto& index : view.classes) for (const auto& e : index.packages) {
            if (e.kind != kKindEditor || e.platform != c.name || e.editor_version != c.version || e.engine_commit != engine_commit_name()) continue;
            if (!entry.file.empty()) {
                const auto package = c.name + " " + c.version;
                error = selected.name == source.name ? "Feed " + source.name + " lists " + package + " twice. Ask its publisher to keep one copy."
                                                     : "More than one source for " + package + ". Choose a single feed by name.";
                return false;
            }
            chosen = index;
            selected = source;
            entry = e;
        }
    }
    if (entry.file.empty()) {
        error = "no editor package " + c.name + " " + c.version + " for " + engine_full_name() + ". Check jage export feeds list." + problems;
        return false;
    }
    location = selected.location;
    archive = entry.file;
    if (is_feed_url(selected.location)) return detail::fetch_archive_bytes(selected, entry, bytes, error);
    return detail::feed_archive(selected.location, entry, archive, bytes, error);
}

bool lock_package(const std::string& name, platform::FileLock& lock, std::string& error) {
    if (!valid_name(name)) { error = "invalid editor package name '" + name + "'"; return false; }
    if (!detail::private_home(export_home(), error)) return false;
    if (!platform::create_directories(base()) || !lock.acquire(platform::join(base(), "." + name + ".lock"))) {
        error = "cannot lock editor package " + name + ". Check the user folder and retry.";
        return false;
    }
    detail::sweep_leftovers(platform::join(base(), name));
    return true;
}

std::string field(const core::json::Value& row, std::string_view key) {
    const auto* v = row.find(key);
    return v && v->type() == core::json::Type::String ? v->as_string() : std::string();
}
}  // namespace

bool pack_editor_package(const EditorPackageChange& c, std::string& file, std::string& error) {
    if (!valid_name(c.name) || !valid_version(c.version) || c.feed.empty() == c.archive.empty()) {
        error = "give a lower-case package name, a version such as 1.0.0, and either feed or out";
        return false;
    }
    Bytes bytes;
    if (!platform::read_file_bounded(c.assembly, kMaxAssembly, bytes)) { error = "cannot read " + c.assembly + " (limit 64 MiB)"; return false; }
    if (!check_code(bytes, error)) return false;
    const auto snapshot = platform::ScopedTempDir::private_in(platform::process_temp_directory(), "editor-package");
    const auto dll = snapshot.child(kAssembly);
    if (snapshot.path().empty() || !platform::write_file(dll, bytes)) { error = "cannot stage tools.dll"; return false; }
    ExportPackResult out;
    auto& m = out.manifest;
    m.kind = kKindEditor;
    m.platform = m.display_name = c.name;
    m.editor_version = c.version;
    m.engine_version = engine_version_name();
    m.engine_commit = engine_commit_name();
    m.access = c.access.empty() ? "public" : c.access;
    SigningKey key;
    const platform::WipeOnExit clear(key.seed.data(), key.seed.size());
    if (!valid_access_class(m.access, error)) return false;
    if (!c.key.empty()) {
        if (!detail::editor_signing_key(c.key, key, m, error)) return false;
    } else if (!detail::package_signing_key(m.access, {}, key, out.signing, error)) {
        error += ". For your own tools use jage edit extension.keygen and pack with key=<fingerprint>.";
        return false;
    }
    const auto name = detail::feed_file_name(m);
    file = c.feed.empty() ? c.archive : platform::join(c.feed, name);
    if (!feed_file_name_valid(name)) { error = "use a shorter editor package name and version"; return false; }
    if (!c.feed.empty() && !detail::check_feed_class(c.feed, m.access, key, error)) return false;
    if (!detail::write_package(m, {{"tools.dll", dll, {}}}, key, file, out, error)) return false;
    FeedEntry added;
    return c.feed.empty() || detail::feed_put(c.feed, name, m, {}, out.size, out.sha256, 0, {}, key, added, out.pruned, error);
}

bool install_editor_package(const EditorPackageChange& c, std::string& signing, std::string& error) {
    if (!valid_name(c.name) || !valid_version(c.version) || (!c.feed.empty() && !c.archive.empty())) {
        error = "give the package name and exact version, with at most one of feed and archive";
        return false;
    }
    if (!detail::check_running_engine(error)) return false;
    std::string archive = c.archive, location;
    FeedIndex chosen;
    Bytes bytes;
    if (archive.empty()) {
        if (!fetch(c, bytes, archive, location, chosen, error)) return false;
    } else if (!detail::read_archive_bytes(archive, bytes, error)) return false;
    std::shared_ptr<ZipTree> tree;
    ExportManifest m;
    std::vector<std::string> mismatches;
    if (!detail::open_package_bytes(std::move(bytes), archive, {}, export_home(), tree, m, signing, mismatches, error, nullptr, true)) return false;
    if (!mismatches.empty()) { error = archive + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
    if (!location.empty() && (m.access != chosen.access || m.editor_key != chosen.editor_key)) { error = archive + " has a different signer or class from the feed"; return false; }
    if (!check(m, c.name, c.version, error)) return false;
    Bytes dll;
    if (!tree->read(kAssembly, dll) || !check_code(dll, error)) return false;
    if (!detail::editor_author(m, &c, error)) return false;
    if (!location.empty() && !check_feed_generation(export_home(), location, chosen, true, error)) return false;
    platform::FileLock lock;
    if (!lock_package(c.name, lock, error)) return false;
    const auto partial = platform::join(base(), "." + c.name + ".partial-" + std::to_string(platform::current_process_id()));
    return detail::extract_package(*tree, archive, m, {}, {}, partial, platform::join(base(), c.name), error);
}

bool remove_editor_package(const std::string& name, std::string& error) {
    platform::FileLock lock;
    if (!lock_package(name, lock, error)) return false;
    const auto folder = platform::join(base(), name);
    if (!platform::is_directory(folder)) { error = "no editor package " + name + " installed"; return false; }
    return detail::remove_aside(folder, error);
}

EditorPackage editor_package(const std::string& name, const std::string& version) {
    EditorPackage p;
    p.name = name;
    if (!valid_name(name) || (!version.empty() && !valid_version(version))) { p.error = "invalid package " + name + " " + version; return p; }
    const auto folder = platform::join(base(), name);
    p.path = platform::join(folder, kAssembly);
    std::string text, signature;
    ExportManifest m;
    if (!detail::read_installed_manifest(folder, text, signature)) { p.error = "no installed editor package " + name; return p; }
    if (!detail::read_signed_manifest(text, signature, {}, export_home(), m, p.signing, p.error, true) || !check(m, name, version, p.error) ||
        !detail::editor_author(m, nullptr, p.error)) return p;
    if (!platform::read_file_below(folder, kAssembly, m.files.front().size, p.bytes) || detail::hash_hex(p.bytes) != m.files.front().sha256) {
        p.error = name + "/tools.dll does not match its signed manifest";
        return p;
    }
    if (check_code(p.bytes, p.error)) p.version = m.editor_version;
    return p;
}

std::string EditorRequirement::install() const { return "jage edit extension.install name=" + name + " version=" + version; }

std::string EditorPackages::missing() const {
    std::string message = error;
    for (const auto& r : required) if (!r.problem.empty()) {
        if (!message.empty()) message += "\n";
        message += r.problem + ". " + r.purpose + ". Run " + r.install();
    }
    return message;
}

EditorPackages editor_packages(const core::json::Value& settings, bool all) {
    EditorPackages out;
    std::set<std::string> names;
    if (const auto* rows = settings.find("editor_extensions")) {
        if (rows->type() != core::json::Type::Array) { out.error = "settings.editor_extensions needs an array"; return out; }
        for (const auto& row : rows->as_array()) {
            EditorRequirement r;
            r.name = field(row, "name");
            r.version = field(row, "version");
            r.below = field(row, "below");
            r.purpose = field(row, "purpose");
            if (!valid_name(r.name) || !valid_version(r.version) || r.purpose.empty() ||
                (row.find("below") && (!valid_version(r.below) || assets::compare_package_versions(r.version, r.below) >= 0)) ||
                !names.insert(r.name).second) {
                out.error = "settings.editor_extensions needs distinct package names, a version, an optional higher below and a purpose";
                return out;
            }
            out.required.push_back(std::move(r));
        }
    }
    if (all) {
        std::vector<platform::FileInfo> files;
        if (platform::list_directory(base(), files))
            for (const auto& file : files) if (file.directory && valid_name(file.name)) names.insert(file.name);
    }
    for (const auto& name : names) {
        auto p = editor_package(name, {});
        for (auto& r : out.required) if (r.name == name) {
            r.installed = p.version;
            if (!p.error.empty()) r.problem = name + " " + r.version + " required, " + p.error;
            else if (r.below.empty() ? p.version != r.version : !assets::version_in_range(p.version, {r.version, r.below}))
                r.problem = name + " needs " + r.version + (r.below.empty() ? "" : " up to but excluding " + r.below) + ", installed " + p.version;
            if (!r.problem.empty()) p.error = r.problem;
        }
        if (all) out.packages.push_back(std::move(p));
    }
    return out;
}
}  // namespace jage::build
