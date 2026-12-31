// The parts of an engine package: made beside its core, fetched into an installed engine, removed (manual 01, "Engine parts").
#include "jage/build/engine_parts.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <utility>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/zip.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

using core::json::Object;
using core::json::Value;

constexpr std::string_view kSymbolsPart = "symbols";
constexpr std::string_view kSourceFile = "source.json";
constexpr std::string_view kSourceFormat = "jage-engine-source";
constexpr std::size_t kPackBatch = std::size_t{256} << 20;
constexpr std::int64_t kLockWaitNs = std::int64_t{600} * 1000000000;

std::string prefix() { return std::string(kEngineFolder) + "/"; }

std::string joined(const std::vector<std::string>& list) {
    std::string s;
    for (const std::string& x : list) s += (s.empty() ? "" : ", ") + x;
    return s;
}

std::vector<const ExportFile*> files_of(const ExportManifest& m, std::string_view part) {
    std::vector<const ExportFile*> out;
    for (const ExportFile& f : m.files)
        if (f.component == part) out.push_back(&f);
    return out;
}

bool file_matches(const std::string& path, const ExportFile& f) {
    std::vector<std::uint8_t> bytes;
    return platform::read_file_bounded(path, f.size, bytes) && bytes.size() == f.size && detail::hash_hex(bytes) == f.sha256;
}

bool part_matches(const InstalledEngine& x, const std::vector<const ExportFile*>& files) {
    return std::all_of(files.begin(), files.end(), [&](const ExportFile* f) { return file_matches(platform::join(x.folder, f->path.substr(prefix().size())), *f); });
}

// what one rename moves in or out: the topmost folders the part has for itself, else its files; in path order, so the last one moved in brings its first file
std::vector<std::string> units_of(const ExportManifest& m, std::string_view part) {
    std::map<std::string, bool, std::less<>> shared;
    const auto folders = [&](const std::string& path, const auto& each) {
        for (std::size_t slash = path.find('/', prefix().size()); slash != std::string::npos; slash = path.find('/', slash + 1))
            if (!each(path.substr(prefix().size(), slash - prefix().size()))) return;
    };
    for (const ExportFile& f : m.files) folders(f.path, [&](std::string folder) { bool& s = shared[std::move(folder)]; s = s || f.component != part; return true; });
    std::vector<std::string> out;
    for (const ExportFile& f : m.files) {
        if (f.component != part) continue;
        std::string unit = f.path.substr(prefix().size());
        folders(f.path, [&](std::string folder) { if (shared[folder]) return true; unit = std::move(folder); return false; });
        if (out.empty() || out.back() != unit) out.push_back(std::move(unit));
    }
    return out;
}

struct RemovedFolder {
    std::string path;
    ~RemovedFolder() { if (platform::exists(path)) (void)platform::remove_directory(path); }
};

// each unit the engine holds moved aside and back: Windows keeps a folder in its place while a program has a file of it open
bool moves_out(const std::string& folder, const std::vector<std::string>& units, const std::string& aside, std::string& held, std::string& error) {
    if (!platform::create_directories(aside)) { error = "cannot write " + aside; return false; }
    for (std::size_t i = 0; i < units.size(); ++i) {
        const std::string from = platform::join(folder, units[i]), to = platform::join(aside, std::to_string(i));
        if (!platform::exists(from)) continue;
        if (!platform::rename(from, to, &error)) { held = from; return false; }
        (void)platform::rename(to, from);
    }
    return true;
}

// the units of `staging` moved into the engine, one that is there moved aside first; a failure puts everything back, `held` names what did not move out
bool move_in(const std::string& staging, const std::string& folder, const std::vector<std::string>& units, const std::string& aside, std::string& held, std::string& error) {
    struct Step { std::string to, old; };
    std::vector<Step> steps;
    if (!platform::create_directories(aside)) { error = "cannot write " + aside; return false; }
    for (std::size_t i = units.size(); i-- > 0;) {
        Step s{platform::join(folder, units[i]), platform::join(aside, std::to_string(i))};
        std::string why;
        const bool had = platform::exists(s.to);
        if ((!had || platform::rename(s.to, s.old, &why)) && platform::create_directories(std::string(platform::parent_path(s.to))) && platform::rename(platform::join(staging, units[i]), s.to, &why)) {
            if (!had) s.old.clear();
            steps.push_back(std::move(s));
            continue;
        }
        if (had && platform::exists(s.to)) held = s.to;
        else if (had) (void)platform::rename(s.old, s.to);
        for (std::size_t k = steps.size(); k-- > 0;) {
            (void)platform::rename(steps[k].to, platform::join(aside, "new-" + std::to_string(k)));
            if (!steps[k].old.empty()) (void)platform::rename(steps[k].old, steps[k].to);
        }
        error = held.empty() ? "cannot write " + s.to + (why.empty() ? std::string() : ": " + why) : why;
        return false;
    }
    return true;
}

bool read_engine_source(const std::string& folder, FeedSource& out) {
    Value v;
    std::string ignored;
    const std::string file = platform::join(std::string(platform::parent_path(folder)), std::string(kSourceFile));
    if (!platform::exists(file) || !detail::read_json_file(file, v, ignored) || v.type() != core::json::Type::Object || detail::string_or_empty(v, "format") != kSourceFormat) return false;
    out = FeedSource{detail::string_or_empty(v, "name"), detail::string_or_empty(v, "location"), detail::string_or_empty(v, "token_file"), detail::string_or_empty(v, "pin")};
    return !out.location.empty();
}

// the feed the engine came from first, read as it is configured now, then the other configured feeds
std::vector<FeedSource> sources_of(const std::string& home, const InstalledEngine& x) {
    std::vector<FeedSource> configured, out;
    std::string ignored;
    (void)read_feed_sources(home, configured, ignored);
    if (FeedSource from; read_engine_source(x.folder, from)) {
        const auto same = std::find_if(configured.begin(), configured.end(), [&](const FeedSource& s) { return s.location == from.location; });
        out.push_back(same != configured.end() ? *same : from);
    }
    for (FeedSource& s : configured)
        if (std::none_of(out.begin(), out.end(), [&](const FeedSource& o) { return o.location == s.location; })) out.push_back(std::move(s));
    return out;
}

// another installed engine that holds the part's files with the same bytes
bool twin_engine(const std::string& home, const InstalledEngine& x, const std::vector<const ExportFile*>& files, InstalledEngine& twin) {
    std::vector<InstalledEngine> engines;
    std::vector<std::string> problems;
    std::string ignored;
    if (!list_engines(home, engines, problems, ignored)) return false;
    for (InstalledEngine& e : engines) {
        if (platform::normalize_as_used(e.folder) == platform::normalize_as_used(x.folder)) continue;
        const bool all = std::all_of(files.begin(), files.end(), [&](const ExportFile* f) {
            const auto it = std::lower_bound(e.manifest.files.begin(), e.manifest.files.end(), f->path, [](const ExportFile& a, const std::string& p) { return a.path < p; });
            return it != e.manifest.files.end() && it->path == f->path && it->sha256 == f->sha256 && platform::exists(platform::join(e.folder, f->path.substr(prefix().size())));
        });
        if (all) { twin = std::move(e); return true; }
    }
    return false;
}

std::string engine_name(const InstalledEngine& x) { return "engine " + x.manifest.engine_version + (x.manifest.engine_version.find('+') == std::string::npos ? "+" + x.manifest.engine_commit : std::string()); }

bool changes(const InstalledEngine& x, std::string& error) {
    if (!x.app.empty()) error = engine_name(x) + " lies complete in " + x.app + ", which its signature keeps as it is: no part of it is installed or removed";
    return x.app.empty();
}

bool find_part(const InstalledEngine& x, std::string_view name, EnginePart& out, std::string& error) {
    const std::vector<EnginePart> parts = engine_parts(x);
    const auto it = std::find_if(parts.begin(), parts.end(), [&](const EnginePart& p) { return p.name == name; });
    if (it != parts.end()) { out = *it; return true; }
    if (parts.empty()) { error = engine_name(x) + " came as one package and has no parts to fetch"; return false; }
    std::vector<std::string> names;
    for (const EnginePart& p : parts) names.push_back(p.name);
    error = engine_name(x) + " has no part " + std::string(name) + "; its parts are " + joined(names);
    return false;
}

// the engine lock, waited for while another process installs, updates or removes an engine
bool lock_engines(const std::string& home, const std::string& what, detail::EngineLock& lock, ProgressSink* progress, std::string& error) {
    const std::int64_t until = platform::monotonic_ns() + kLockWaitNs;
    for (bool busy = false; !lock.acquire(home, what, error, &busy);) {
        if (!busy || platform::monotonic_ns() > until || !report_progress(progress, "wait for another engine operation", 0, 0, error)) return false;
        platform::sleep_ns(200000000);
    }
    error.clear();
    return true;
}

// The part's archive as a tree over checked bytes, from a feed; `why` collects what each feed answered.
bool part_from_feeds(const std::string& home, const std::vector<FeedSource>& sources, const EngineArchivePart& row, const std::string& access, ProgressSink* progress, ZipTree& tree, std::string& from,
                     std::string& why, bool& stopped, std::string& needs_access) {
    for (const FeedSource& s : sources) {
        std::vector<std::uint8_t> bytes;
        std::string error;
        const std::string name = s.name.empty() ? s.location : s.name;
        if (is_feed_url(s.location)) {
            detail::Download file;
            bool refused = false;
            if (detail::fetch_file(home, s, access, row.file, row.size, row.sha256, file, error, progress, &refused) && !platform::read_file_bounded(file.file, row.size, bytes)) error = "cannot read " + file.file;
            if (error == kProgressStopped) { why = error; stopped = true; return false; }
            if (refused && needs_access.empty()) needs_access = "an access code for the feed " + name + ", which this machine does not have (" + error + ")";
        } else {
            FeedEntry e;
            e.file = row.file;
            e.size = row.size;
            e.sha256 = row.sha256;
            std::string archive;
            if (!platform::exists(platform::join(s.location, row.file))) error = "the folder " + s.location + (platform::is_directory(s.location) ? " holds no " + row.file : " is not there");
            else (void)detail::feed_archive(s.location, e, archive, bytes, error);
        }
        if (error.empty() && tree.open_owned(std::move(bytes), "", error)) { from = name; return true; }
        why += (why.empty() ? "" : "; ") + name + ": " + error;
    }
    if (why.empty()) why = "no feed is configured";
    return false;
}

}  // namespace

std::string_view engine_part_purpose(std::string_view part) noexcept {
    if (part == kPartDotnet) return "the .NET SDK, which compiles a project's C#";
    if (part == kPartAot) return "the NativeAOT packs, which make a game's native library";
    if (part == kPartCharacter) return "optional figure data";
    if (part == kPartDxil) return "the shader compiler for Windows games, DXC";
    if (part == kPartLld) return "the linker for a Linux game's native C#";
    if (part == kPartFontsCjk) return "the fonts of Japanese, Korean and traditional Chinese";
    if (part == kPartPlayer) return "this system's player, which a built game ships";
    if (part == kPartRuntimes) return "the players of other platforms";
    return part;
}

std::string download_size(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / 1e6);
    return buf;
}

bool find_engine(std::string_view home, std::string_view commit, InstalledEngine& out, std::string& error) { return detail::named_engine(detail::package_home(home), commit, out, error); }

std::vector<EnginePart> engine_parts(const InstalledEngine& x) {
    std::vector<EnginePart> out;
    for (const EngineArchivePart& p : x.manifest.parts) {
        if (!std::binary_search(x.manifest.components.begin(), x.manifest.components.end(), p.name)) continue;
        const std::string names[] = {p.name};
        out.push_back(EnginePart{p.name, p.size, component_bytes(x.manifest, names), std::find(x.components.begin(), x.components.end(), p.name) != x.components.end()});
    }
    return out;
}

namespace detail {

bool write_engine_archives(ExportManifest& m, std::vector<PackageSource> sources, const SigningKey& key, const EnginePackOptions& o, ExportPackResult& out, std::vector<EngineArchive>* archives,
                           std::string& error) {
    std::sort(sources.begin(), sources.end(), [](const PackageSource& a, const PackageSource& b) { return a.path < b.path; });
    // every file read, hashed and deflated once; the core, the parts and the full package share the packed entries
    const auto pack = [&](const std::vector<PackageSource>& from, bool listed, std::vector<PackedZipEntry>& to) {
        std::vector<ZipEntry> batch;
        std::size_t bytes = 0;
        for (const PackageSource& s : from) {
            ZipEntry e{s.path, {}, true, s.executable};
            if (!platform::read_file(s.file, e.data)) { error = "cannot read " + s.file; return false; }
            if (listed) m.files.push_back(ExportFile{e.name, e.data.size(), hash_hex(e.data), s.component, s.executable});
            bytes += e.data.size();
            batch.push_back(std::move(e));
            if (bytes < kPackBatch) continue;
            pack_zip_entries(std::move(batch), to);
            batch = {};
            bytes = 0;
        }
        pack_zip_entries(std::move(batch), to);
        return true;
    };
    m.files.clear();
    m.parts.clear();
    std::vector<PackedZipEntry> entries;
    if (!pack(sources, true, entries)) return false;
    const std::string feed = o.feed.empty() ? std::string() : platform::normalize_as_used(o.feed);
    const auto write = [&](const std::string& path, const std::vector<std::uint8_t>& zip) {
        std::vector<std::uint8_t> there;
        if (platform::read_file_bounded(path, zip.size(), there) && there == zip) return true;
        if (platform::create_directories(std::string(platform::parent_path(path))) && platform::write_file(path, zip)) return true;
        error = "cannot write " + path;
        return false;
    };
    const auto part_archive = [&](const std::string& name, const std::vector<const PackedZipEntry*>& of, std::string file) {
        std::vector<std::uint8_t> zip;
        if (!write_zip(of, zip, error)) return false;
        EngineArchivePart row{name, {}, hash_hex(zip), zip.size()};
        // named by its content: the archive of an unchanged part is one file for every engine of a feed
        row.file = file.empty() ? "engine-part-" + m.system + "-" + name + "-" + row.sha256.substr(0, 16) + std::string(kArchiveNames.export_ending) : std::move(file);
        m.parts.push_back(row);
        return feed.empty() || write(platform::join(feed, row.file), zip);
    };
    for (const std::string& c : m.components) {
        if (c == kKindEngine || c == kPartRuntimes) continue;
        std::vector<const PackedZipEntry*> of;
        for (std::size_t i = 0; i < sources.size(); ++i)
            if (sources[i].component == c) of.push_back(&entries[i]);
        if (!part_archive(c, of, {})) return false;
    }
    if (!o.symbols.empty()) {
        std::vector<std::string> rels;
        std::vector<PackageSource> from;
        std::vector<PackedZipEntry> packed;
        std::vector<const PackedZipEntry*> of;
        const std::string root = platform::normalize_as_used(o.symbols);
        if (!walk_files(root, false, rels, error)) return false;
        for (const std::string& rel : rels) from.push_back(PackageSource{std::string(kSymbolsPart) + "/" + rel, platform::join(root, rel), {}, false});
        if (!pack(from, false, packed)) return false;
        for (const PackedZipEntry& e : packed) of.push_back(&e);
        if (!part_archive(std::string(kSymbolsPart), of, std::string(kSymbolsArchive) + feed_file_name(m).substr(std::string_view("engine-").size()))) return false;
    }
    std::sort(m.parts.begin(), m.parts.end(), [](const EngineArchivePart& a, const EngineArchivePart& b) { return a.name < b.name; });
    // the manifest stored, not deflated: a reader verifies its signature before it inflates or parses anything
    std::vector<ZipEntry> head(2);
    const std::string text = write_export_manifest(m);
    head[0].name = std::string(kArchiveNames.manifest);
    head[0].data.assign(text.begin(), text.end());
    const std::string sig = signature_text(key, head[0].data, m.access);
    head[1].name = std::string(kArchiveNames.signature);
    head[1].data.assign(sig.begin(), sig.end());
    std::vector<PackedZipEntry> signed_head;
    pack_zip_entries(std::move(head), signed_head);
    const auto archive = [&](bool core, const std::string& path, std::uint64_t& size, std::string& sha256) {
        std::vector<const PackedZipEntry*> of{&signed_head[0], &signed_head[1]};
        for (std::size_t i = 0; i < sources.size(); ++i)
            if (!core || sources[i].component == kKindEngine) of.push_back(&entries[i]);
        std::vector<std::uint8_t> zip;
        if (!write_zip(of, zip, error)) return false;
        size = zip.size();
        sha256 = hash_hex(zip);
        return write(path, zip);
    };
    const std::string name = feed_file_name(m);
    out.archive = feed.empty() ? platform::normalize_as_used(o.out) : platform::join(feed, name);
    if (!archive(false, out.archive, out.size, out.sha256)) return false;
    if (archives != nullptr) {
        archives->push_back(EngineArchive{{}, std::string(platform::file_name(out.archive)), out.sha256, out.size});
        for (const EngineArchivePart& p : m.parts) archives->push_back(EngineArchive{p.name, p.file, p.sha256, p.size});
    }
    out.pruned = FeedPruned{};
    if (feed.empty()) return true;
    // the parts before the engine that names them
    FeedEntry added;
    for (const EngineArchivePart& p : m.parts)
        if (p.name != kSymbolsPart && !feed_put(feed, p.file, m, p.name, p.size, p.sha256, o.keep, o.keep_commits, key, added, out.pruned, error)) return false;
    EngineArchive core{std::string(kEngineCore), feed_file_name(m, kEngineCore), {}, 0};
    if (!archive(true, platform::join(feed, core.file), core.size, core.sha256) || !feed_put(feed, core.file, m, kEngineCore, core.size, core.sha256, o.keep, o.keep_commits, key, added, out.pruned, error)) return false;
    if (archives != nullptr) archives->push_back(core);
    return feed_put(feed, name, m, {}, out.size, out.sha256, o.keep, o.keep_commits, key, added, out.pruned, error);
}

void record_engine_source(const std::string& folder, const FeedSource& source) {
    Object o{{"format", Value(kSourceFormat)}, {"version", Value(std::int64_t{1})}, {"location", Value(source.location)}};
    if (!source.name.empty()) o.emplace_back("name", Value(source.name));
    if (!source.token_file.empty()) o.emplace_back("token_file", Value(source.token_file));
    if (!source.pin.empty()) o.emplace_back("pin", Value(source.pin));
    (void)platform::write_text(platform::join(std::string(platform::parent_path(folder)), std::string(kSourceFile)), core::json::write(Value(std::move(o))));
}

void forget_engine_source(const std::string& folder) { (void)platform::remove_file(platform::join(std::string(platform::parent_path(folder)), std::string(kSourceFile))); }

}  // namespace detail

// a folder made and removed again: what the system allows, which no mode or attribute says
static bool may_write(const std::string& folder) {
    // two threads of one process ask at once
    static std::atomic<std::uint32_t> asked{0};
    const RemovedFolder probe{platform::join(folder, ".jage-write-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(++asked))};
    return platform::create_directories(probe.path);
}

// one process downloads a part, another that needs it waits and finds it installed; who holds the engine lock never waits for one that needs it next
static bool lock_download(const std::string& home, const EngineArchivePart& row, platform::FileLock& lock, ProgressSink* progress, std::string& error) {
    const std::string folder = platform::join(home, "downloads"), path = platform::join(folder, "feed-" + row.sha256.substr(0, 16) + ".part.lock");
    if (!platform::create_private_directories(folder)) { error = "cannot create " + folder; return false; }
    for (bool busy = false; !lock.acquire(path, &busy);) {
        if (!busy) { error = "cannot lock " + path; return false; }
        if (!report_progress(progress, "download " + row.file, 0, row.size, error)) return false;
        platform::sleep_ns(200000000);
    }
    return true;
}

bool install_engine_part(const EnginePartOptions& o, EnginePartResult& out, std::string& error) {
    out = EnginePartResult{};
    const std::string home = detail::package_home(o.home);
    InstalledEngine& x = out.engine;
    if (!detail::private_home(home, error) || !detail::named_engine(home, o.commit, x, error) || !changes(x, error) || !find_part(x, o.part, out.part, error)) return false;
    const ExportManifest& m = x.manifest;
    const std::vector<const ExportFile*> files = files_of(m, o.part);
    const auto finish = [&] {
        x.components = detail::installed_components(x);
        out.part.installed = true;
        return true;
    };
    const auto remember = [&] { if (o.remember && o.sources.size() == 1) detail::record_engine_source(x.folder, o.sources[0]); };
    if (part_matches(x, files)) return finish();

    const auto row = std::find_if(m.parts.begin(), m.parts.end(), [&](const EngineArchivePart& p) { return p.name == o.part; });
    const std::string what = "the part " + o.part + " (" + std::string(engine_part_purpose(o.part)) + ", " + download_size(row->size) + ") of " + engine_name(x);
    const auto tree = std::make_shared<ZipTree>();
    InstalledEngine twin;
    for (const std::string& folder : {std::string(platform::parent_path(x.folder)), x.folder})
        if (!may_write(folder)) {
            error = what + " cannot be installed: " + (platform::refused_by_confinement() ? detail::not_allowed(folder) : "this user may not write into " + folder);
            return false;
        }
    const std::vector<std::string> units = units_of(m, o.part);
    const std::string parent(platform::parent_path(x.folder)), pid = std::to_string(platform::current_process_id()), aside_path = platform::join(parent, ".engine.removed-" + pid);
    std::string held;
    const auto in_use = [&] {
        if (!held.empty()) error = what + " cannot be replaced: " + held + " does not move (" + error + "), a program has a file of it open. Close JAGE and run jage engine part install " + o.part + " --commit " + m.engine_commit;
        return false;
    };
    // a held part is damaged here: whether it can be replaced is known before its download
    if (std::any_of(units.begin(), units.end(), [&](const std::string& u) { return platform::exists(platform::join(x.folder, u)); })) {
        detail::EngineLock lock;
        if (!lock_engines(home, "engine part install " + o.part, lock, o.progress, error)) return false;
        if (part_matches(x, files)) return finish();
        const RemovedFolder aside{aside_path};
        (void)platform::remove_directory(aside.path);
        if (!moves_out(x.folder, units, aside.path, held, error)) return in_use();
    }
    platform::FileLock download;
    if (!o.archive.empty()) {
        std::vector<std::uint8_t> bytes;
        if (!detail::read_archive_bytes(o.archive, bytes, error) || !tree->open_owned(std::move(bytes), "", error)) return false;
        out.from = platform::normalize_as_used(o.archive);
    } else if (o.sources.empty() && twin_engine(home, x, files, twin)) {
        out.from = twin.folder;
    } else {
        std::string why, needs_access;
        bool stopped = false;
        if (!detail::EngineLock::held(home) && !lock_download(home, *row, download, o.progress, error)) return false;
        if (part_matches(x, files)) return finish();
        if (!part_from_feeds(home, o.sources.empty() ? sources_of(home, x) : o.sources, *row, m.access, o.progress, *tree, out.from, why, stopped, needs_access)) {
            error = stopped ? why
                    : !needs_access.empty() ? what + " needs " + needs_access + ": ask the feed's operator for an access file and run jage engine part install " + o.part + " --access-file <file>"
                            : what + " is not installed and does not download: " + why + ". Connect to the feed and try again, or bring it from another machine: jage engine part install " + o.part +
                                  " --from <the feed's " + row->file + ", or the engine's full package>";
            return false;
        }
    }
    detail::EngineLock lock;
    if (!lock_engines(home, "engine part install " + o.part, lock, o.progress, error)) return false;
    if (part_matches(x, files)) return finish();
    if (!report_progress(o.progress, "unpack " + o.part, 0, out.part.bytes, error)) return false;
    detail::sweep_leftovers(x.folder);
    const RemovedFolder staging{platform::join(parent, ".engine.partial-" + pid)}, aside{aside_path};
    (void)platform::remove_directory(staging.path);
    (void)platform::remove_directory(aside.path);
    std::uint64_t done = 0, shown = 0;
    for (const ExportFile* f : files) {
        const std::string rel = f->path.substr(prefix().size()), path = platform::join(staging.path, rel);
        std::vector<std::uint8_t> bytes;
        platform::FileInfo info;
        if (!platform::create_directories(std::string(platform::parent_path(path)))) { error = "cannot write " + path; return false; }
        const bool written = twin.folder.empty() ? tree->stat(f->path, info) && info.size == f->size && tree->read(f->path, bytes) && detail::hash_hex(bytes) == f->sha256 && platform::write_file(path, bytes)
                                                 : platform::copy_file(platform::join(twin.folder, rel), path) && file_matches(path, *f);
        if (!written) { error = what + " is refused: " + rel + " of " + out.from + " is missing or not the file the engine's signed manifest names"; return false; }
        if (f->executable && !platform::set_executable(path)) { error = "cannot mark " + path + " executable"; return false; }
        done += f->size;
        if (done - shown < (std::uint64_t{16} << 20)) continue;
        shown = done;
        if (!report_progress(o.progress, "unpack " + o.part, done, out.part.bytes, error)) return false;
    }
    if (!move_in(staging.path, x.folder, units, aside.path, held, error)) return in_use();
    (void)detail::record_verified(m, platform::normalize_as_used(x.folder), prefix(), {o.part}, detail::verified_cache_file(m.engine_commit), true);
    remember();
    return finish();
}

bool remove_engine_part(std::string_view home_in, std::string_view commit, std::string_view part, EnginePartResult& out, std::string& error) {
    out = EnginePartResult{};
    const std::string home = detail::package_home(home_in);
    InstalledEngine& x = out.engine;
    if (!detail::named_engine(home, commit, x, error) || !changes(x, error) || !find_part(x, part, out.part, error)) return false;
    detail::EngineLock lock;
    if (!lock.acquire(home, "engine part remove " + std::string(part), error)) return false;
    detail::sweep_leftovers(x.folder);
    const RemovedFolder aside{platform::join(std::string(platform::parent_path(x.folder)), ".engine.removed-" + std::to_string(platform::current_process_id()))};
    (void)platform::remove_directory(aside.path);
    if (!platform::create_directories(aside.path)) { error = "cannot write " + aside.path; return false; }
    const std::vector<std::string> units = units_of(x.manifest, part);
    bool any = false;
    for (std::size_t i = 0; i < units.size(); ++i) {
        const std::string from = platform::join(x.folder, units[i]);
        if (!platform::exists(from)) continue;
        any = true;
        if (platform::rename(from, platform::join(aside.path, std::to_string(i)))) continue;
        for (std::size_t k = 0; k < i; ++k)
            if (platform::exists(platform::join(aside.path, std::to_string(k)))) (void)platform::rename(platform::join(aside.path, std::to_string(k)), platform::join(x.folder, units[k]));
        error = "cannot remove " + from + ": a file of it is in use";
        return false;
    }
    if (!any) { error = engine_name(x) + " does not hold the part " + std::string(part); return false; }
    x.components = detail::installed_components(x);
    out.part.installed = false;
    return true;
}

static bool running_part(std::string_view part, EnginePart& out) {
    InstalledEngine x;
    std::string ignored;
    const std::string root = engine_root_directory();
    if ((engine_app(root).empty() && !detail::holds_manifest(detail::engine_manifest_folder(root))) || !detail::named_engine(detail::package_home({}), {}, x, ignored) || !x.running) return false;
    return find_part(x, part, out, ignored);
}

bool running_engine_lacks(std::string_view part, EnginePart& out) { return running_part(part, out) && !out.installed; }

bool running_engine_lacks(std::string_view part) {
    EnginePart x;
    return running_engine_lacks(part, x);
}

bool running_engine_has(std::string_view part) {
    EnginePart x;
    return running_part(part, x) && x.installed;
}

}  // namespace jage::build
