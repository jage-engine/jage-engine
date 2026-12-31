// Engine packages: the installed engine packed, installed per user and commit beside others, selected, verified (manual 01, "Engine packages").
#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <set>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/engine_selection.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/feed.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

using core::json::Value;

constexpr std::string_view kIdentityFormat = "jage-engine";
#if defined(_WIN32)
constexpr std::string_view kProgramSuffix = ".exe";
#else
constexpr std::string_view kProgramSuffix = "";
#endif

std::string engine_prefix() { return std::string(kEngineFolder) + "/"; }

std::string joined(const std::vector<std::string>& list) {
    std::string s;
    for (const std::string& x : list) s += (s.empty() ? "" : ", ") + x;
    return s;
}

bool commit_name(std::string_view s) { return engine_commit_name(s); }

std::string engine_folder(std::string_view home, std::string_view commit) { return platform::join(platform::join(std::string(home), std::string(commit)), std::string(kEngineFolder)); }

bool same_folder(const std::string& a, const std::string& b) {
    const std::string ra = platform::resolved_path(a), rb = platform::resolved_path(b);
    return !ra.empty() && ra == rb;
}

std::atomic<InstalledToolCheck> installed_tool_check{nullptr};

bool running_package(const std::string& root) {
    if (!engine_app(root).empty()) return true;
    const auto check = installed_tool_check.load();
    return detail::holds_manifest(detail::engine_manifest_folder(root)) && (check == nullptr || !check(root));
}

// the installed engines' commits below the home, sorted; none, with `whole` false, when the home cannot be read to its end
std::vector<std::string> installed_commits(const std::string& home, bool* whole = nullptr) {
    std::vector<std::string> out;
    std::vector<platform::FileInfo> entries;
    const bool read = platform::list_if_there(home, entries);
    if (whole != nullptr) *whole = read;
    if (!read) return out;
    for (const platform::FileInfo& e : entries)
        if (e.directory && commit_name(e.name) && detail::holds_manifest(engine_folder(home, e.name))) out.push_back(e.name);
    return out;
}

// an installed engine by its name: the commit, a prefix of it or the full commit, with engine modules their -m part too
bool find_installed(const std::string& home, std::string_view commit, std::string& folder, std::string& error) {
    std::vector<std::string> hits, with_modules;
    for (const std::string& c : installed_commits(home)) {
        if (c == commit) { folder = engine_folder(home, c); return true; }
        if (commit_pin_names(c, commit)) hits.push_back(c);
        else if (c.starts_with(commit)) with_modules.push_back(c);
    }
    // a shortened commit an engine with modules begins with as well
    if (hits.size() == 1 && commit.size() < hits[0].size()) hits.insert(hits.end(), with_modules.begin(), with_modules.end());
    if (hits.size() == 1) { folder = engine_folder(home, hits[0]); return true; }
    error = hits.empty() ? "no engine of commit " + std::string(commit) + " is installed in " + home : "the commit " + std::string(commit) + " names " + std::to_string(hits.size()) + " installed engines: " + hits[0] + " and " + hits[1];
    return false;
}

bool read_app_engine(const std::string& folder, InstalledEngine& out, std::string& error) {
    const std::string file = platform::join(std::string(platform::parent_path(folder)), std::string(kEngineAppParts));
    Value v;
    if (!detail::read_json_file(file, v, error)) return false;
    ExportManifest& m = out.manifest;
    m.kind = std::string(kKindEngine);
    m.engine_commit = detail::string_or_empty(v, "commit");
    m.engine_version = detail::string_or_empty(v, "version");
    m.system = detail::string_or_empty(v, "system");
    m.access = detail::string_or_empty(v, "class");
    m.components = {std::string(kKindEngine)};
    if (const Value* parts = v.find("parts"); parts != nullptr && parts->type() == core::json::Type::Array)
        for (const Value& p : parts->as_array()) m.parts.push_back({.name = detail::string_or_empty(p, "name"), .file = {}, .sha256 = {}});
    std::sort(m.parts.begin(), m.parts.end(), [](const EngineArchivePart& a, const EngineArchivePart& b) { return a.name < b.name; });
    for (const EngineArchivePart& p : m.parts) m.components.push_back(p.name);
    std::sort(m.components.begin(), m.components.end());
    if (!commit_name(m.engine_commit) || m.parts.empty()) { error = file + " is no list of an engine's parts"; return false; }
    out.components = m.components;
    out.app = engine_app(folder);
    out.folder = folder;
    return true;
}

// an app's engine by the app's signature, which covers every file and names a changed one
bool verify_app(InstalledEngine& x, std::string& error) {
    codesign::Report r;
    if (!codesign::verify(x.app, codesign::Kind::AppleBundle, r, error)) return false;
    x.signing = r.signer;
    return true;
}

bool read_installed(const std::string& folder, InstalledEngine& out, std::string& error) {
    if (!engine_app(folder).empty()) return read_app_engine(folder, out, error);
    std::string text, sig;
    const std::string signed_in = detail::engine_manifest_folder(folder);
    if (!detail::read_installed_manifest(signed_in, text, sig)) {
        error = folder + " holds no signed manifest: no engine package installed it";
        return false;
    }
    if (!detail::read_signed_manifest(text, sig, {}, export_home(), out.manifest, out.signing, error)) {
        // the key of one build counts for the folder this jage runs from and nowhere else
        if (!same_folder(engine_root_directory(), folder) || !detail::read_own_manifest(engine_build_key(), engine_commit_name(), text, sig, out.manifest, out.signing)) return false;
        error.clear();
    }
    if (out.manifest.kind != kKindEngine) { error = folder + " holds the manifest of an export package"; return false; }
    out.folder = folder;
    return true;
}

std::vector<std::string> present_components(const InstalledEngine& x) { return detail::installed_components(x); }

std::string current_folder(const std::string& home) { return platform::join(home, std::string(kEngineCurrent)); }
std::string selection_file(const std::string& home) { return platform::join(current_folder(home), std::string(kEngineSelection)); }

// <home>/<commit>/engine for a selection's commit: a folder of the home, no link on the way; `error` says why not
bool selected_folder(const std::string& home, std::string_view commit, std::string& folder, std::string& error) {
    const std::string c(commit), engine = engine_folder(home, c);
    if (!platform::is_directory(engine)) { error = "it names " + c + "/engine, which is no folder of " + home; return false; }
    const std::string real = platform::resolved_path(engine), base = platform::resolved_path(home);
    if (platform::is_link(platform::join(home, c)) || platform::is_link(engine) || base.empty() || real != platform::join(platform::join(base, c), std::string(kEngineFolder))) {
        error = "it names " + c + "/engine, which leads out of " + home + " through a link";
        return false;
    }
    folder = engine;
    return true;
}

// the engine a current link of an earlier engine points at, read without following the link; `error` when it names none of the home
bool linked_engine(const std::string& home, std::string& commit, std::string& folder, std::string& error) {
    const std::string link = current_folder(home);
    std::string target;
    if (!platform::read_directory_link(link, target)) { error = "cannot read the link " + link; return false; }
    const std::string at = platform::normalize_as_used(platform::is_absolute(target) ? target : platform::join(home, target));
    commit = std::string(platform::file_name(platform::parent_path(at)));
    if (platform::file_name(at) != kEngineFolder || !commit_name(commit) || !same_folder(at, engine_folder(home, commit)) || !selected_folder(home, commit, folder, error) ||
        !detail::holds_manifest(folder)) {
        error = "the link " + link + " of an earlier engine points at " + target + ", no installed engine of " + home + ": jage engine use <commit> replaces it";
        return false;
    }
    return true;
}

// the folder a writer builds the new current in, renamed into place; one a dead process left is finished or removed by the next writer
constexpr std::string_view kCurrentNext = ".current.next-";

// .current.next-<pid> holding a selection, when no current is there: a process died between removing a link of an earlier engine and the rename
std::string interrupted_current(const std::string& home, const std::vector<platform::FileInfo>& entries) {
    if (platform::exists(current_folder(home)) || platform::is_link(current_folder(home))) return {};
    for (const platform::FileInfo& e : entries)
        if (e.name.starts_with(kCurrentNext) && !e.link && e.directory && platform::is_regular_file(platform::join(platform::join(home, e.name), std::string(kEngineSelection))))
            return e.name;
    return {};
}
std::string interrupted_current(const std::string& home) {
    std::vector<platform::FileInfo> entries;
    return platform::list_directory(home, entries) ? interrupted_current(home, entries) : std::string();
}

// the launcher at `dest`: the engine's own jage-launcher, else the one beside this program; one there already stays when neither is
bool place_launcher(const std::string& dest, const std::string& engine, std::string& error) {
    const std::string name = std::string(kEngineLauncher) + std::string(kProgramSuffix);
    const std::string sources[] = {platform::join(platform::join(engine, "bin"), name), platform::join(platform::executable_directory(), name)};
    std::vector<std::uint8_t> bytes;
    if (detail::launcher_source(sources, bytes).empty()) {
        if (platform::exists(dest)) return true;
        error = "no " + name + " in " + platform::join(engine, "bin") + " or beside this program in " + platform::executable_directory() + ": a shell would find no jage in " +
                std::string(platform::parent_path(dest));
        return false;
    }
    return detail::replace_launcher(dest, bytes, error);
}

// a folder made as current is: `selected` naming <commit>/engine and the launcher bin/jage
bool write_current(const std::string& dir, const std::string& engine, std::string_view commit, std::string& error) {
    const std::string file = platform::join(dir, std::string(kEngineSelection)), target = std::string(commit) + "/" + std::string(kEngineFolder);
    if (!place_launcher(platform::join(platform::join(dir, "bin"), "jage" + std::string(kProgramSuffix)), engine, error)) return false;
    if (!platform::write_text(file, target + "\n")) { error = "cannot write " + file + " naming " + target; return false; }
    return true;
}

// the selection read without following a link and checked; a link of an earlier engine read as it is, and the folder a dead migration left; nothing written
bool read_current(const std::string& home, std::string& folder, std::string& error) {
    folder.clear();
    error.clear();
    if (platform::is_link(current_folder(home))) {
        std::string commit;
        return linked_engine(home, commit, folder, error);
    }
    std::string holder(kEngineCurrent);
    if (!platform::exists(current_folder(home)) && (holder = interrupted_current(home)).empty()) return true;
    const std::string relative = holder + "/" + std::string(kEngineSelection), file = platform::join(home, relative);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_below(home, relative, kEngineSelectionLimit, bytes)) {
        if (!platform::exists(file) && !platform::is_link(file)) return true;
        error = file + " is refused: no file of one name and at most " + std::to_string(kEngineSelectionLimit) + " bytes that reads without following a link";
        return false;
    }
    const std::string text(bytes.begin(), bytes.end());
    const std::string_view commit = engine_selection_commit(text);
    if (commit.empty()) { error = file + " is refused: it holds " + detail::shown_selection(text) + ", not one line <commit>/engine"; return false; }
    if (!selected_folder(home, commit, folder, error)) { error = file + " is refused: " + error; return false; }
    return true;
}

void mark(const std::string& current, InstalledEngine& x) {
    const platform::EngineRootAccess own_engine(platform::EngineRoot::Engine, engine_root_directory(), false);
    x.current = !current.empty() && same_folder(current, x.folder);
    x.running = same_folder(engine_root_directory(), x.folder);
}

void mark_in(const std::string& home, InstalledEngine& x) {
    std::string current, ignored;
    (void)read_current(home, current, ignored);
    mark(current, x);
}

bool pick_from_feed(const std::string& feed, const EngineInstallOptions& o, const std::string& home, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& feed_class, std::string& error) {
    FeedIndex index;
    if (!read_feed_index(feed, {}, home, index, error) || !check_feed_generation(home, feed_location(feed), index, true, error)) return false;
    const FeedEntry* pick = choose_engine(index.packages, o.commit, error, o.full, o.version);
    if (pick == nullptr) { error = "the feed " + feed + " has " + error; return false; }
    feed_class = index.access;
    return detail::feed_archive(feed, *pick, archive, bytes, error);
}

// the components of the engine installed at `dest` that the archive lacks and whose files are the ones its manifest names: an install over it keeps them
std::vector<std::string> kept_components(const ExportManifest& m, const std::vector<std::string>& archived, const std::string& dest) {
    std::vector<std::string> out;
    for (const std::string& c : m.components) {
        if (std::find(archived.begin(), archived.end(), c) != archived.end()) continue;
        const bool whole = std::all_of(m.files.begin(), m.files.end(), [&](const ExportFile& f) {
            std::vector<std::uint8_t> bytes;
            return f.component != c || (platform::read_file_bounded(platform::join(dest, f.path.substr(engine_prefix().size())), f.size, bytes) && bytes.size() == f.size && detail::hash_hex(bytes) == f.sha256);
        });
        if (whole) out.push_back(c);
    }
    return out;
}

}  // namespace

void set_installed_tool_check(InstalledToolCheck check) noexcept { installed_tool_check.store(check); }

bool pack_engine(const EnginePackOptions& o, ExportPackResult& out, std::string& error, std::vector<EngineArchive>* archives) {
    out = ExportPackResult{};
    if (archives != nullptr) archives->clear();
    if (o.out.empty() == o.feed.empty()) { error = "an engine package goes to --out <file> or into --feed <folder>, one of them"; return false; }
    if (!valid_access_class(o.access, error)) return false;
    if (o.access != "public" && o.access != "licensed") { error = "an engine package is of the class public or licensed: a vendor class carries a platform's runtime, never the engine"; return false; }
    const std::string root = platform::normalize_as_used(o.root.empty() ? engine_root_directory() : o.root);
    if (platform::exists(platform::join(root, "CMakeCache.txt"))) {
        error = root + " is a build tree: pack the folder cmake --install writes (cmake --install <build> --prefix <dir>, then jage engine pack --root <dir>)";
        return false;
    }
    Value id;
    const std::string identity = platform::join(root, std::string(kEngineIdentity));
    if (!detail::read_json_file(identity, id, error)) { error = root + " is no installed engine: it holds no " + std::string(kEngineIdentity) + " (" + error + ")"; return false; }
    ExportManifest& m = out.manifest;
    m.kind = std::string(kKindEngine);
    std::string format;
    if (!detail::object_at(id, identity, error) || !detail::string_member(id, "format", identity, format, error) || !detail::string_member(id, "version", identity, m.engine_version, error) ||
        !detail::string_member(id, "commit", identity, m.engine_commit, error) || !detail::string_member(id, "platform", identity, m.platform, error) ||
        !detail::string_member(id, "system", identity, m.system, error))
        return false;
    if (format != kIdentityFormat) { error = identity + " is no " + std::string(kIdentityFormat); return false; }
    if (!commit_name(m.engine_commit)) { error = "the engine in " + root + " names no commit (" + m.engine_commit + ", built outside a checkout): an engine package is bound to its commit"; return false; }
    m.modules = detail::identity_modules(id);
    if (m.modules.empty() != engine_modules_part(m.engine_commit).empty()) { error = identity + " names the commit " + m.engine_commit + " and " + (m.modules.empty() ? "no" : std::to_string(m.modules.size())) + " engine modules: its name has an -m part with engine modules only"; return false; }
    if (const Value* derivs = id.find("derivations"); derivs != nullptr && derivs->type() == core::json::Type::Object) {
        for (const auto& [k, dv] : derivs->as_object()) {
            if (dv.is_number() && dv.as_int() >= 0) m.derivations[k] = dv.as_int();
        }
    }
    if (o.platform_names == nullptr || !o.platform_names(m.platform, m.display_name, m.family)) {
        m.display_name = m.platform;
        m.family = "desktop";
    }
    Value rt;
    std::string ignored;
    m.graphics = detail::read_json_file(platform::join(root, "player/runtime/runtime.json"), rt, ignored) ? detail::string_or_empty(rt, "graphics") : std::string("none");
    m.hosts = {m.platform};
    m.access = o.access;
    SigningKey key;
    if (!detail::package_signing_key(o.access, o.signing_key, key, out.signing, error)) {
        // the key of this build signs this engine's archive and no feed, which other engines read
        if (o.access != "public" || !o.feed.empty() || engine_build_key().empty() || key.public_hex() != engine_build_key()) return false;
        out.signing = "build";
        error.clear();
    }
    // every file of the folder, dot files included (the SDK's .version), its manifest of an earlier install left out
    std::vector<std::string> rels;
    if (!detail::walk_files(root, true, rels, error)) return false;
    std::vector<detail::PackageSource> sources;
    for (const std::string& rel : rels) {
        if (kArchiveNames.meta(rel)) continue;
        const std::string file = platform::join(root, rel);
        const std::string component(engine_component(rel));
        if (std::find(m.components.begin(), m.components.end(), component) == m.components.end()) m.components.push_back(component);
        sources.push_back(detail::PackageSource{engine_prefix() + rel, file, component, platform::is_executable(file)});
    }
    if (std::find(m.components.begin(), m.components.end(), std::string(kKindEngine)) == m.components.end()) { error = root + " holds no file of the component engine"; return false; }
    std::sort(m.components.begin(), m.components.end());
    if (!o.feed.empty() && !detail::check_feed_class(platform::normalize_as_used(o.feed), m.access, key, error)) return false;
    return detail::write_engine_archives(m, std::move(sources), key, o, out, archives, error);
}

bool install_engine(const EngineInstallOptions& o, InstalledEngine& out, std::string& error) {
    FeedSource folder;
    folder.location = platform::is_directory(o.from) ? feed_location(o.from) : std::string();
    return detail::install_engine_from(o, folder.location.empty() ? nullptr : &folder, nullptr, out, error);
}

bool detail::install_engine_from(const EngineInstallOptions& o, const FeedSource* source, ProgressSink* progress, InstalledEngine& out, std::string& error) {
    out = InstalledEngine{};
    if (!detail::check_running_engine(error)) return false;
    const std::string home = detail::package_home(o.home);
    if (!detail::private_home(home, error)) return false;
    detail::EngineLock lock;
    if (!lock.acquire(home, "engine install", error)) return false;
    std::string selected, refused;
    if ((!detail::settle_current_engine(home, o.use, refused) || !read_current(home, selected, refused)) && !o.use) {
        error = refused + ": jage engine install --use, or jage engine use <commit>, writes it again";
        return false;
    }
    std::string archive = platform::normalize_as_used(o.from), feed_class;
    // the archive's bytes read once and kept: the ones checked against the index and the signature are the ones installed
    std::vector<std::uint8_t> bytes;
    if (platform::is_directory(archive)) {
        if (!pick_from_feed(archive, o, home, archive, bytes, feed_class, error)) return false;
    } else if (!o.commit.empty()) {
        error = "an archive names its commit itself: jage engine install --from <archive>, without --commit";
        return false;
    } else if (!platform::read_file_bounded(archive, 0xFFFFFFFFu, bytes)) {
        error = "cannot read " + archive + (platform::exists(archive) ? ", or it is larger than a package can be" : "");
        return false;
    }
    std::shared_ptr<ZipTree> tree;
    std::vector<std::string> mismatches;
    ExportManifest& m = out.manifest;
    if (!detail::open_package_bytes(std::move(bytes), archive, {}, home, tree, m, out.signing, mismatches, error)) return false;
    if (m.kind != kKindEngine) { error = archive + " is the export package of " + m.platform + ": install it with jage export install"; return false; }
    if (!feed_class.empty() && m.access != feed_class) { error = archive + " is an engine package of class " + m.access + ", listed in the feed of class " + feed_class + ": refused"; return false; }
    if (!mismatches.empty()) { error = archive + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
    if (m.system != core::build_platform()) { error = "the engine package is for " + m.system + ", this machine runs " + std::string(core::build_platform()); return false; }
    if (!commit_name(m.engine_commit)) { error = "the engine package names the commit " + m.engine_commit + ", which no engine folder takes"; return false; }
    // its own identity file names the commit the manifest names
    std::vector<std::uint8_t> id_bytes;
    Value id;
    core::json::ParseError perr;
    if (!tree->read(engine_prefix() + std::string(kEngineIdentity), id_bytes) || !core::json::parse(std::string(id_bytes.begin(), id_bytes.end()), id, perr) ||
        detail::string_or_empty(id, "commit") != m.engine_commit) {
        error = archive + " holds no " + std::string(kEngineIdentity) + " naming its commit " + m.engine_commit;
        return false;
    }
    const std::vector<std::string> archived = detail::archive_components(m, *tree);
    std::vector<std::string> components = o.components.empty() ? archived : o.components, apart;
    for (const std::string& c : components) {
        if (!std::binary_search(m.components.begin(), m.components.end(), c)) { error = "the engine package has no component " + c + "; it has " + joined(m.components); return false; }
        if (std::find(archived.begin(), archived.end(), c) == archived.end()) apart.push_back(c);
    }
    if (source == nullptr && !apart.empty()) {
        error = archive + " holds the component" + (archived.size() > 1 ? "s " : " ") + joined(archived) + " and not " + joined(apart) + ": install it, then each part with jage engine part install <part> --from <its archive>";
        return false;
    }
    std::erase_if(components, [&](const std::string& c) { return std::find(apart.begin(), apart.end(), c) != apart.end(); });
    if (std::find(components.begin(), components.end(), std::string(kKindEngine)) == components.end()) components.emplace_back(kKindEngine);
    const std::string dest = engine_folder(home, m.engine_commit);
    if (same_folder(engine_root_directory(), dest)) { error = "this jage runs from " + dest + ": install that engine again from another one"; return false; }
    const std::string partial = platform::join(platform::join(home, m.engine_commit), ".engine.partial-" + std::to_string(platform::current_process_id()));
    const std::vector<std::string> kept = kept_components(m, archived, dest);
    components.insert(components.end(), kept.begin(), kept.end());
    if (!detail::extract_package(*tree, archive, m, engine_prefix(), components, partial, dest, error, kept)) return false;
    tree.reset();
    out.folder = dest;
    out.components = components;
    std::sort(out.components.begin(), out.components.end());
    // the files just written from the verified archive, each as the cache of verified files keys it
    (void)detail::record_verified(m, platform::normalize_as_used(dest), engine_prefix(), out.components, detail::verified_cache_file(m.engine_commit));
    if (o.use || selected.empty()) {
        InstalledEngine used;
        if (!use_engine(home, m.engine_commit, used, error)) return false;
    }
    mark_in(home, out);
    if (source != nullptr) detail::record_engine_source(dest, *source);
    for (const std::string& part : apart) {
        if (std::find(kept.begin(), kept.end(), part) != kept.end()) continue;
        EnginePartOptions po;
        po.home = home;
        po.commit = m.engine_commit;
        po.part = part;
        po.progress = progress;
        EnginePartResult got;
        if (!install_engine_part(po, got, error)) { error = "the engine is installed in " + dest + ", its part " + part + " is not: " + error; return false; }
        out.components = got.engine.components;
    }
    return true;
}

bool verify_engine_archive(std::string_view archive, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error) {
    out = InstalledEngine{};
    mismatches.clear();
    std::shared_ptr<ZipTree> tree;
    if (!detail::open_package(archive, {}, export_home(), tree, out.manifest, out.signing, mismatches, error)) return false;
    if (out.manifest.kind != kKindEngine) { error = std::string(archive) + " is the export package of " + out.manifest.platform + ": jage export verify checks it"; return false; }
    out.components = detail::archive_components(out.manifest, *tree);
    return true;
}

bool verify_engine_folder(std::string_view folder, std::string_view commit, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error) {
    const std::string f = platform::normalize_as_used(folder), expected(commit);
    out = InstalledEngine{};
    mismatches.clear();
    if (!read_installed(f, out, error)) return false;
    if (!expected.empty() && out.manifest.engine_commit != expected) {
        error = "the engine in " + f + " is commit " + out.manifest.engine_commit + ", this jage was built from " + expected + ": install the engine again";
        return false;
    }
    if (!out.app.empty()) return verify_app(out, error);
    // every file hashed, and the rows of those that match written for jage doctor
    detail::VerifyCount count;
    return detail::check_folder_cached(out.manifest, f, engine_prefix(), true, detail::verified_cache_file(out.manifest.engine_commit), false, out.components, mismatches, count, error);
}

bool verify_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::vector<std::string>& mismatches, std::string& error) {
    const std::string h = detail::package_home(home);
    std::string folder;
    if (!find_installed(h, commit, folder, error)) return false;
    if (!verify_engine_folder(folder, {}, out, mismatches, error)) return false;
    if (platform::file_name(platform::parent_path(folder)) != out.manifest.engine_commit) { error = folder + " holds the engine of commit " + out.manifest.engine_commit; return false; }
    mark_in(h, out);
    return true;
}

bool check_running_engine(InstalledEngine& out, std::vector<std::string>& mismatches, bool& packaged, std::size_t& hashed, std::size_t& files, std::string& error) {
    out = InstalledEngine{};
    mismatches.clear();
    hashed = files = 0;
    const std::string root = engine_root_directory();
    packaged = running_package(root);
    if (!packaged) { out.folder = root; return true; }
    const platform::EngineRootAccess own_engine(platform::EngineRoot::Engine, root, false);
    const std::string f = platform::normalize_as_used(root), expected = engine_commit_name();
    if (!read_installed(f, out, error)) return false;
    if (!expected.empty() && out.manifest.engine_commit != expected) {
        error = "the engine in " + f + " is commit " + out.manifest.engine_commit + ", this jage was built from " + expected + ": install the engine again";
        return false;
    }
    if (!out.app.empty()) return out.running = verify_app(out, error);
    detail::VerifyCount count;
    const bool ok = detail::check_folder_cached(out.manifest, f, engine_prefix(), true, detail::verified_cache_file(out.manifest.engine_commit), true, out.components, mismatches, count, error);
    hashed = count.hashed;
    files = count.files;
    if (!ok) return false;
    out.running = true;
    return true;
}

bool verify_running_engine(InstalledEngine& out, std::vector<std::string>& mismatches, bool& packaged, std::string& error) {
    out = InstalledEngine{};
    mismatches.clear();
    const std::string root = engine_root_directory();
    packaged = running_package(root);
    if (!packaged) { out.folder = root; return true; }
    const platform::EngineRootAccess own_engine(platform::EngineRoot::Engine, root, false);
    if (!verify_engine_folder(root, engine_commit_name(), out, mismatches, error)) return false;
    out.running = true;
    return true;
}

// an engine unpacked by hand lies in a folder of the user, of which these files alone are the engine's
static void admit_manifest_reads(const std::string& engine) {
    if (!platform::confined()) return;
    for (const std::string_view name : {kArchiveNames.manifest, kArchiveNames.signature, kEngineAppParts})
        for (const std::string& folder : {engine, std::string(platform::parent_path(engine))}) platform::admit_engine_reads(platform::join(folder, std::string(name)));
}

std::string engine_app(std::string_view engine) {
    const std::string folder = platform::normalize_as_used(engine);
    admit_manifest_reads(folder);
    if (!platform::exists(platform::join(std::string(platform::parent_path(folder)), std::string(kEngineAppParts)))) return {};
    for (std::string at(platform::parent_path(folder)); !at.empty();) {
        const std::string up(platform::parent_path(at));
        if (platform::file_name(at) == "Contents" && std::string_view(platform::file_name(up)).ends_with(".app")) return up;
        if (up == at) break;
        at = up;
    }
    return {};
}

namespace detail {

std::string engine_manifest_folder(const std::string& engine) {
    const std::string beside(platform::parent_path(engine));
    admit_manifest_reads(engine);
    return platform::file_name(engine) == kEngineFolder && !holds_manifest(engine) && holds_manifest(beside) ? beside : engine;
}

std::vector<std::string> installed_components(const InstalledEngine& x) {
    if (!x.app.empty()) return x.manifest.components;
    std::vector<std::string> out;
    for (const std::string& c : x.manifest.components) {
        const auto first = std::find_if(x.manifest.files.begin(), x.manifest.files.end(), [&](const ExportFile& f) { return f.component == c; });
        if (c == kKindEngine || (first != x.manifest.files.end() && platform::exists(platform::join(x.folder, first->path.substr(engine_prefix().size()))))) out.push_back(c);
    }
    return out;
}

std::string app_repair(const std::string& app) { return "download JAGE again and put it in place of " + app; }

std::string repair_advice(const std::string& home, const InstalledEngine& x, const std::vector<std::string>& mismatches) {
    if (!x.app.empty()) return app_repair(x.app);
    std::set<std::string, std::less<>> damaged;
    for (const std::string& m : mismatches)
        if (!m.ends_with(" is not in the manifest")) damaged.emplace(engine_component(m.starts_with(engine_prefix()) ? std::string_view(m).substr(engine_prefix().size()) : std::string_view(m)));
    if (damaged.empty()) return "delete the files the manifest does not name";
    if (!damaged.contains(kKindEngine) && !damaged.contains(kPartRuntimes)) {
        std::string names;
        for (const std::string& p : damaged) names += " " + p;
        return "fetch the damaged part again: jage engine part install" + names + " --commit " + x.manifest.engine_commit;
    }
    if (!same_folder(x.folder, engine_folder(home, x.manifest.engine_commit))) return "unpack the engine's package again into an empty folder";
    return "install the engine again with another engine: jage engine install --from <its package or feed> --commit " + x.manifest.engine_commit;
}

bool named_engine(const std::string& home, std::string_view commit, InstalledEngine& out, std::string& error) {
    out = InstalledEngine{};
    std::string folder = platform::normalize_as_used(engine_root_directory());
    if (!commit.empty()) {
        // the running engine by its own commit, also one no home holds: unpacked by hand, inside an app
        InstalledEngine own;
        std::string ignored;
        const bool running = running_package(folder) && read_installed(folder, own, ignored) && commit_pin_names(own.manifest.engine_commit, commit);
        if (!running && !find_installed(home, commit, folder, error)) return false;
    } else if (!running_package(folder)) {
        if (!read_current(home, folder, error)) return false;
        if (folder.empty()) { error = "no engine package installed this jage, and no engine is current in " + home + ": name one with --commit"; return false; }
    }
    if (!read_installed(folder, out, error)) return false;
    out.components = installed_components(out);
    mark_in(home, out);
    return true;
}

namespace {
struct HeldEngineLock {
    std::string home;
    int depth = 0;
};
constinit thread_local std::optional<HeldEngineLock> t_engine_lock_slot;
HeldEngineLock& held_engine_lock() noexcept { return t_engine_lock_slot ? *t_engine_lock_slot : t_engine_lock_slot.emplace(); }
}  // namespace

EngineLock::~EngineLock() { release(); }

void EngineLock::release() noexcept {
    if (!counted_) return;
    counted_ = false;
    lock_.release();
    HeldEngineLock& held = held_engine_lock();
    if (--held.depth == 0) held.home.clear();
}

bool EngineLock::held(const std::string& home) noexcept {
    const HeldEngineLock& lock = held_engine_lock();
    return lock.depth > 0 && lock.home == home;
}

bool EngineLock::acquire(const std::string& home, std::string_view what, std::string& error, bool* busy_out) {
    HeldEngineLock& held = held_engine_lock();
    if (busy_out != nullptr) *busy_out = false;
    if (held.depth > 0 && held.home == home) {
        ++held.depth;
        counted_ = true;
        return true;
    }
    const std::string locks = platform::join(home, "locks"), file = platform::join(locks, "engine.lock");
    bool busy = false;
    if (!platform::create_directories(locks) || !lock_.acquire(file, &busy)) {
        std::string note;
        (void)platform::FileLock::read_note(file, note);
        if (busy_out != nullptr) *busy_out = busy;
        error = busy ? "another engine operation runs in " + home + (note.empty() ? std::string() : ": " + note) : "cannot lock " + file;
        return false;
    }
    (void)lock_.write_note(std::string(what) + ", process " + std::to_string(platform::current_process_id()));
    if (held.depth == 0) held.home = home;
    ++held.depth;
    counted_ = true;
    return true;
}

std::string shown_selection(std::string_view text) {
    if (text.ends_with("\n")) text.remove_suffix(1);
    std::string s;
    for (const char c : text.substr(0, 64)) s += c >= 0x20 && c < 0x7f ? c : '?';
    return "'" + s + (text.size() > 64 ? "...'" : "'");
}

namespace {

// the launcher's leftovers beside `dest`: one set aside while it ran (deleted once free) and a dead process's copy
void sweep_launchers(const std::string& dest) {
    const std::string bin(platform::parent_path(dest)), name(platform::file_name(dest));
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(bin, entries)) return;
    for (const platform::FileInfo& e : entries) {
        const std::string path = platform::join(bin, e.name), old = "." + name + ".old-", next = "." + name + ".next-";
        if (e.name.starts_with(old)) { (void)platform::remove_file(path); continue; }
        if (!e.name.starts_with(next)) continue;
        const std::string digits = e.name.substr(next.size());
        if (digits.empty() || digits.size() > 9 || digits.find_first_not_of("0123456789") != std::string::npos) continue;
        const auto pid = static_cast<std::uint32_t>(std::stoul(digits));
        if (pid != platform::current_process_id() && !platform::process_alive(pid)) (void)platform::remove_file(path);
    }
}

}  // namespace

std::string launcher_source(std::span<const std::string> sources, std::vector<std::uint8_t>& bytes) {
    for (const std::string& s : sources)
        if (platform::exists(s) && !platform::is_directory(s) && platform::read_file(s, bytes)) return s;
    bytes.clear();
    return {};
}

bool replace_launcher(const std::string& dest, std::span<const std::uint8_t> bytes, std::string& error) {
    sweep_launchers(dest);
    std::vector<std::uint8_t> there;
    if (platform::read_file(dest, there) && std::equal(there.begin(), there.end(), bytes.begin(), bytes.end())) return true;
    const std::string bin(platform::parent_path(dest)), pid = std::to_string(platform::current_process_id());
    const std::string next = platform::join(bin, "." + std::string(platform::file_name(dest)) + ".next-" + pid);
    if (!platform::create_directories(bin) || !platform::write_file(next, bytes) || !platform::set_executable(next)) {
        (void)platform::remove_file(next);
        error = "cannot write " + next;
        return false;
    }
#if defined(_WIN32)
    static std::atomic<std::uint32_t> asides{0};
    const std::string aside = platform::join(bin, "." + std::string(platform::file_name(dest)) + ".old-" + pid + "-" + std::to_string(asides.fetch_add(1) + 1));
    const bool moved = platform::exists(dest) && platform::rename(dest, aside);
#else
    const std::string aside;
    const bool moved = false;
#endif
    if (platform::rename(next, dest)) {
        if (moved) (void)platform::remove_file(aside);
        return true;
    }
    (void)platform::remove_file(next);
    if (moved) (void)platform::rename(aside, dest);
    error = "cannot write " + dest;
    return false;
}

bool rename_folder(const std::string& from, const std::string& to) {
#if defined(_WIN32)
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (platform::rename(from, to)) return true;
        platform::sleep_ns(25'000'000);
    }
#endif
    return platform::rename(from, to);
}

bool settle_current_engine(const std::string& home, bool foreign, std::string& error) {
    EngineLock lock;
    if (!lock.acquire(home, "engine selection", error)) return false;
    const std::string current = current_folder(home);
    const bool link = platform::is_link(current);
    std::vector<platform::FileInfo> entries;
    if (platform::list_directory(home, entries))
        for (const platform::FileInfo& e : entries) {
            if (!e.name.starts_with(kCurrentNext)) continue;
            const std::string path = platform::join(home, e.name);
            // the only selection of the home: renamed, or left as it is for readers and the next writer
            if (!link && !e.link && e.name == interrupted_current(home, entries)) {
                if (rename_folder(path, current)) continue;
                error = "cannot rename " + path + " to " + current;
                return false;
            }
            (void)(e.link ? platform::remove_link(path) : platform::remove_directory(path));
        }
    if (!link) return true;
    std::string commit, folder, why;
    const bool named = linked_engine(home, commit, folder, why);
    if (!named && !foreign) { error = why; return false; }
    const std::string next = platform::join(home, std::string(kCurrentNext) + std::to_string(platform::current_process_id()));
    if (named && !write_current(next, folder, commit, error)) { (void)platform::remove_directory(next); return false; }
    if (!platform::remove_link(current)) { (void)platform::remove_directory(next); error = "cannot remove the link " + current + " of an earlier engine"; return false; }
    // a failed rename leaves the folder, which readers take and the next writer renames
    if (named && !rename_folder(next, current)) { error = "cannot rename " + next + " to " + current; return false; }
    return true;
}

bool check_running_engine(std::string& error) {
    InstalledEngine self;
    std::vector<std::string> mismatches;
    bool packaged = false;
    if (!verify_running_engine(self, mismatches, packaged, error)) {
        error = "this engine's own installation in " + engine_root_directory() + " is refused: " + error + (self.app.empty() ? std::string() : ": " + app_repair(self.app));
        return false;
    }
    if (mismatches.empty()) return true;
    error = "this engine's own installation in " + self.folder + " does not verify: " + summary(mismatches) + "; " + repair_advice(package_home({}), self, mismatches);
    return false;
}

}  // namespace detail

std::uint64_t component_bytes(const ExportManifest& m, std::span<const std::string> components) {
    std::uint64_t n = 0;
    for (const ExportFile& f : m.files)
        if (std::find(components.begin(), components.end(), f.component) != components.end()) n += f.size;
    return n;
}

Value engine_json(const InstalledEngine& x) {
    core::json::Array components, parts;
    for (const std::string& c : x.components) components.emplace_back(c);
    for (const EnginePart& p : engine_parts(x))
        parts.emplace_back(core::json::Object{{"name", Value(p.name)}, {"installed", Value(p.installed)}, {"download", Value(p.download)}, {"bytes", Value(p.bytes)}});
    return Value(core::json::Object{{"commit", Value(x.manifest.engine_commit)}, {"version", Value(x.manifest.engine_version)}, {"system", Value(x.manifest.system)},
                                    {"class", Value(x.manifest.access)}, {"signing", Value(x.signing)}, {"components", Value(std::move(components))}, {"parts", Value(std::move(parts))},
                                    {"files", Value(static_cast<std::uint64_t>(x.manifest.files.size()))}, {"bytes", Value(component_bytes(x.manifest, x.components))},
                                    {"folder", Value(x.folder)}, {"current", Value(x.current)}, {"running", Value(x.running)}});
}

bool list_engines(std::string_view home, std::vector<InstalledEngine>& out, std::vector<std::string>& problems, std::string& error) {
    out.clear();
    problems.clear();
    error.clear();
    const std::string h = detail::package_home(home);
    std::string current, ignored;
    (void)read_current(h, current, ignored);
    bool whole = true;
    const std::vector<std::string> commits = installed_commits(h, &whole);
    if (!whole) { error = "cannot read " + h + " to its end, so the installed engines are not known"; return false; }
    for (const std::string& c : commits) {
        InstalledEngine x;
        std::string why;
        if (!read_installed(engine_folder(h, c), x, why)) { problems.push_back(c + ": " + why); continue; }
        x.components = present_components(x);
        mark(current, x);
        out.push_back(std::move(x));
    }
    return true;
}

bool current_engine_folder(std::string_view home, std::string& folder, std::string& error) { return read_current(detail::package_home(home), folder, error); }

std::string launched_program(std::string_view program) {
    const std::string p = platform::normalize_as_used(program);
    const std::string bin(platform::parent_path(p)), current(platform::parent_path(bin));
    if (platform::file_name(bin) != "bin" || platform::file_name(current) != kEngineCurrent || !platform::exists(platform::join(current, std::string(kEngineSelection)))) return p;
    std::string folder, ignored;
    if (!current_engine_folder(platform::parent_path(current), folder, ignored) || folder.empty()) return p;
    return platform::join(platform::join(folder, "bin"), std::string(platform::file_name(p)));
}

bool use_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::string& error) {
    out = InstalledEngine{};
    const std::string h = detail::package_home(home);
    std::string folder;
    detail::EngineLock lock;
    if (!find_installed(h, commit, folder, error) || !lock.acquire(h, "engine use", error) || !read_installed(folder, out, error)) return false;
    if (!detail::settle_current_engine(h, true, error)) return false;
    const std::string current = current_folder(h), file = selection_file(h);
    if ((platform::exists(current) && !platform::is_directory(current)) || platform::is_link(file) || platform::is_directory(file)) {
        error = current + " is no folder of the current engine's selection: remove it, jage engine use makes it";
        return false;
    }
    // the launcher first, then the selection in one rename: no moment without a selection
    if (!write_current(current, folder, out.manifest.engine_commit, error)) return false;
    out.components = present_components(out);
    mark(folder, out);
    return true;
}

bool remove_engine(std::string_view home, std::string_view commit, bool& was_current, std::string& error) {
    was_current = false;
    const std::string h = detail::package_home(home);
    std::string folder;
    detail::EngineLock lock;
    if (!find_installed(h, commit, folder, error) || !lock.acquire(h, "engine remove", error)) return false;
    if (same_folder(engine_root_directory(), folder)) { error = "this jage runs from " + folder + ": remove it with another engine"; return false; }
    std::string unsettled;
    (void)detail::settle_current_engine(h, false, unsettled);
    detail::sweep_leftovers(folder);
    std::string current, ignored;
    (void)read_current(h, current, ignored);
    was_current = !current.empty() && same_folder(current, folder);
    // out of the way in one rename first: a file in use leaves the engine whole and current
    const std::string aside = platform::join(std::string(platform::parent_path(folder)), ".engine.removed-" + std::to_string(platform::current_process_id()));
    (void)platform::remove_directory(aside);
    if (!platform::rename(folder, aside)) { error = "cannot remove " + folder + ": a file of it is in use"; return false; }
    if (was_current && !platform::remove_file(selection_file(h))) { (void)platform::rename(aside, folder); error = "cannot remove " + selection_file(h); return false; }
    if (!platform::remove_directory(aside)) { error = "removed " + folder + ", and its files in " + aside + " could not all be deleted"; return false; }
    // the commit's folder goes with its last entry; its export packages stay; its needs of the tool home go
    const std::string parent(platform::parent_path(folder));
    (void)platform::remove_file(tool_needs_file(h, platform::file_name(parent)));
    detail::forget_engine_source(folder);
    std::vector<platform::FileInfo> left;
    if (platform::list_directory(parent, left) && left.empty()) (void)platform::remove_directory(parent);
    return true;
}


bool parse_engine_identity(std::string_view json_text, EngineIdentityInfo& out, std::string& error) {
    out = EngineIdentityInfo{};
    error.clear();
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(json_text, v, perr) || v.type() != core::json::Type::Object) {
        error = "engine.json is not a JSON object" + (perr.message.empty() ? std::string() : ": " + perr.message);
        return false;
    }
    if (const auto* x = v.find("version"); x != nullptr && x->type() == core::json::Type::String) out.version = x->as_string();
    if (const auto* x = v.find("commit"); x != nullptr && x->type() == core::json::Type::String) out.commit = x->as_string();
    if (const auto* x = v.find("platform"); x != nullptr && x->type() == core::json::Type::String) out.platform = x->as_string();
    if (const auto* x = v.find("system"); x != nullptr && x->type() == core::json::Type::String) out.system = x->as_string();
    if (const auto* x = v.find("revision"); x != nullptr && x->type() == core::json::Type::Int && x->as_int() >= 0)
        out.revision = static_cast<std::uint64_t>(x->as_int());
    if (const auto* d = v.find("derivations"); d != nullptr && d->type() == core::json::Type::Object) {
        for (const auto& [k, val] : d->as_object()) {
            if (val.type() == core::json::Type::Int) out.derivations[k] = val.as_int();
        }
    }
    return !out.commit.empty();
}

bool read_engine_identity(std::string_view folder, EngineIdentityInfo& out, std::string& error) {
    std::string text;
    const std::string file = platform::join(folder, std::string(kEngineIdentity));
    if (!platform::read_text(file, text)) {
        error = "cannot read " + file;
        return false;
    }
    return parse_engine_identity(text, out, error);
}

bool exec_engine(std::string_view home_in, std::string_view commit, std::span<const std::string_view> command_args, int& exit_code, std::string& error) {
    exit_code = 1;
    error.clear();
    // an engine from before JAGE_CONFINE would run outside the folders of the MCP call that started this process
    if (platform::confinement() != nullptr) {
        error = "engine exec is refused in a process an MCP call started: it puts another engine in its place";
        return false;
    }
    if (!commit_name(commit)) {
        error = "engine exec: '" + std::string(commit) + "' is not a valid commit prefix";
        return false;
    }
    const std::string home = detail::package_home(home_in);
    std::string folder, matched;
    core::EnginePin pin;
    pin.commit = std::string(commit);
    pin.present = true;
    if (!platform::find_pinned_engine(home, pin, folder, matched) && !find_installed(home, commit, folder, error)) return false;
    const std::string program = platform::installed_engine_program(folder);
    if (!platform::exists(program)) {
        error = "installed engine " + folder + " has no executable " + program;
        return false;
    }
    if (platform::run_in_place(platform::ProgramClass::Engine, program, command_args, exit_code)) return true;
    error = "cannot start " + program;
    return false;
}

}  // namespace jage::build
