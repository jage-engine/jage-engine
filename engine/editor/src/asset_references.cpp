// Find References and Show in Finder: who names an asset by id or by path, and where it lies (manual 14, "Project window").
#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "asset_text.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/source_stamp.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr int kMaxSearchAttempts = 3;

std::string parent_of(std::string_view path) { const std::size_t slash = path.rfind('/'); return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash)); }
std::string below(const std::string& folder, const std::string& name) { return folder.empty() ? name : folder + "/" + name; }
bool inside(std::string_view path, std::string_view folder) { return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/'; }

// Raw src= and url() link targets of a markup or stylesheet text, decoded for markup and unresolved against a folder.
void each_raw_link(std::string_view text, bool markup, const std::function<void(std::string)>& visit) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool src = text.substr(i, 4) == "src=";
        if (!src && text.substr(i, 4) != "url(") continue;
        std::size_t start = i + 4;
        const char quote = start < text.size() && (text[start] == '"' || text[start] == '\'') ? text[start] : '\0';
        if (quote != '\0') ++start; else if (src) continue;
        const std::size_t end = text.find(quote != '\0' ? quote : ')', start);
        if (end == std::string_view::npos) return;
        std::string link(text.substr(start, end - start));
        if (markup) link = text_refs::decoded(std::move(link));
        visit(std::move(link));
        i = end;
    }
}

// Whether the string that starts at `at` is the value of a "stable" key.
bool stable_value(std::string_view text, std::size_t at) {
    constexpr std::string_view kKey = "\"stable\"";
    if (at == 0 || text[at - 1] != '"') return false;
    std::string_view before = text.substr(0, at - 1);
    const auto trim = [&] { while (!before.empty() && (before.back() == ' ' || before.back() == '\t' || before.back() == '\n' || before.back() == '\r')) before.remove_suffix(1); };
    trim();
    if (!before.ends_with(':')) return false;
    before.remove_suffix(1);
    trim();
    return before.ends_with(kKey);
}

void sort_once(std::vector<std::uint64_t>& ids) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

void extract_hex_ids(std::string_view text, std::vector<std::uint64_t>& out, std::vector<std::uint64_t>& stables) {
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    for (std::size_t i = 0; i < text.size();) {
        if (!hex(text[i])) { ++i; continue; }
        std::size_t end = i;
        while (end < text.size() && hex(text[end])) ++end;
        if (end - i == 16) {
            out.push_back(assets::AssetId::parse(text.substr(i, 16)).value);
            if (stable_value(text, i)) stables.push_back(out.back());
        }
        i = end;
    }
    sort_once(out);
    sort_once(stables);
}

// What a scene file says of its objects beside their ids: ParsedFile::objects and ParsedFile::derives.
void read_objects(std::string_view text, text_refs::ParsedFile& out) {
    const auto next = [&](std::size_t i) { while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) ++i; return i; };
    const auto is = [&](std::size_t i, char c) { return i < text.size() && text[i] == c; };
    // the id as extract_hex_ids takes it
    const auto id_at = [&](std::size_t i) { return is(i, '"') && is(i + 17, '"') && text.substr(i + 1, 16).find_first_not_of("0123456789abcdefABCDEF") == std::string_view::npos; };
    std::size_t ids = 0, components = 0, children = 0, stables = 0, open = 0;
    bool any = false, listed = false, whole = true, instances = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '{' || c == '[') { ++open; any = true; }
        if (c == '}' || c == ']') { whole = whole && open != 0; open -= open != 0 ? 1 : 0; listed = listed && open > 1; }
        if (c != '"') continue;
        const std::size_t start = ++i;
        while (i < text.size() && text[i] != '"') i += text[i] == '\\' ? 2 : 1;
        whole = whole && i < text.size();
        const std::string_view word = text.substr(start, std::min(i, text.size()) - start);
        const std::size_t after = next(std::min(i, text.size() - 1) + 1);
        if (!is(after, ':')) {
            if (listed && open == 2) out.objects.emplace_back(word);
            continue;
        }
        listed = word == "objects" && open == 1 && is(next(after + 1), '[');
        instances = instances || word == "prefab";
        ids += word == "id" ? 1 : 0;
        components += word == "components" ? 1 : 0;
        children += word == "children" ? 1 : 0;
        stables += word == "stable" && id_at(next(after + 1)) ? 1 : 0;
    }
    out.derives = !any || !whole || open != 0 || instances || std::max({ids, components, children}) > stables;
}

std::shared_ptr<const text_refs::ParsedFile> parse_text_file(text_refs::ParseMode mode, std::string_view text) {
    auto out = std::make_shared<text_refs::ParsedFile>();
    if (mode == text_refs::ParseMode::Markup || mode == text_refs::ParseMode::Style) {
        std::unordered_set<std::string> seen;
        each_raw_link(text, mode == text_refs::ParseMode::Markup, [&](std::string link) {
            if (!link.empty() && seen.insert(link).second) out->raw_links.push_back(std::move(link));
        });
        return out;
    }
    extract_hex_ids(text, out->ids, out->stables);
    if (mode == text_refs::ParseMode::Data) read_objects(text, *out);
    const bool python = mode == text_refs::ParseMode::CodePython;
    if (mode == text_refs::ParseMode::Code || python) out->has_resources = text.find("Resources") != std::string_view::npos;
    std::unordered_set<std::string> seen;
    text_refs::each_string(text, [&](std::string_view inner) {
        if (inner.empty()) return;
        std::string s(inner);
        if (seen.insert(s).second) out->strings.push_back(std::move(s));
    }, python);
    return out;
}
}  // namespace

namespace text_refs {

struct ParsedKey {
    core::ContentHash hash;
    ParseMode mode = ParseMode::Data;
    [[nodiscard]] constexpr auto operator<=>(const ParsedKey&) const noexcept = default;
};
struct ParsedKeyHash {
    std::size_t operator()(const ParsedKey& k) const noexcept {
        return static_cast<std::size_t>(k.hash.high ^ (k.hash.low * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(k.mode) << 56));
    }
};
struct FileStamp {
    platform::FileIdentity id;
    bool settled = false;
    core::ContentHash hash;
    ParseMode mode = ParseMode::Data;
};

class TextSearchCache {
public:
    std::mutex mutex;
    std::unordered_map<std::string, FileStamp> by_path;
    std::unordered_map<ParsedKey, std::shared_ptr<const ParsedFile>, ParsedKeyHash> by_hash;
    TextSearchStats last_stats;
    std::function<void(std::size_t, std::size_t)> mid_hook;
};

namespace {
struct SearchCacheState : CommandState {
    std::string project;
    std::uint64_t project_rev = 0;
    std::shared_ptr<TextSearchCache> cache;
    std::uint64_t paths_rebuilds = 0;
    std::shared_ptr<const PathSet> cached_paths;
};

SearchCacheState& search_state(Session& s) {
    std::unique_ptr<CommandState>& slot = s.command_state("assets.search_cache");
    if (slot == nullptr) slot = std::make_unique<SearchCacheState>();
    auto& st = static_cast<SearchCacheState&>(*slot);
    if (st.cache == nullptr || st.project != s.project_folder() || st.project_rev != s.project_revision()) {
        st.project = s.project_folder();
        st.project_rev = s.project_revision();
        st.cache = std::make_shared<TextSearchCache>();
        st.paths_rebuilds = 0;
        st.cached_paths.reset();
    }
    return st;
}
}  // namespace

std::shared_ptr<TextSearchCache> text_search_cache(Session& s) { return search_state(s).cache; }

void set_text_search_mid_hook(Session& s, std::function<void(std::size_t done, std::size_t total)> hook) {
    const std::shared_ptr<TextSearchCache> cache = text_search_cache(s);
    const std::lock_guard lock(cache->mutex);
    cache->mid_hook = std::move(hook);
}

bool read_paths(Session& s, const CommandArgs& a, std::vector<std::string>& out, std::string& error) {
    std::vector<std::string> given;
    if (const Value* list = a.get("paths"); list != nullptr && list->type() == Type::Array) { for (const Value& v : list->as_array()) if (v.type() == Type::String) given.push_back(v.as_string()); }
    else if (const std::string one = a.str("paths", a.str("path")); !one.empty()) given.push_back(one);
    return tidy_paths(s, std::move(given), out, error);
}
bool tidy_paths(Session& s, std::vector<std::string> given, std::vector<std::string>& out, std::string& error) {
    const AssetIndex& index = asset_index(s);
    for (std::string& p : given) {
        while (p.ends_with('/')) p.pop_back();
        if (p.empty() || (index.item(p) == AssetIndex::kNone && index.folder(p) == AssetIndex::kNone)) { error = "no asset or folder " + (p.empty() ? std::string("named") : "at " + p) + " below assets/"; return false; }
    }
    for (const std::string& p : given)
        if (std::find(out.begin(), out.end(), p) == out.end() && std::none_of(given.begin(), given.end(), [&](const std::string& q) { return inside(p, q); })) out.push_back(p);
    if (out.empty()) error = "pass paths: assets or folders below assets/";
    return !out.empty();
}

bool asset_full(Session& s, std::string_view path, std::string& full, std::string& error) {
    if (s.assets() != nullptr && assets::project_file(s.assets()->project(), path, full, error)) return true;
    error = "assets/" + std::string(path) + " is refused: " + (error.empty() ? "no asset database" : error);
    return false;
}

std::shared_ptr<const PathSet> asset_paths(Session& s) {
    const AssetIndex& index = asset_index(s);
    SearchCacheState& st = search_state(s);
    if (st.cached_paths != nullptr && st.paths_rebuilds == index.rebuilds()) return st.cached_paths;
    auto out = std::make_shared<PathSet>();
    out->reserve(index.items().size() + index.folders().size());
    for (const AssetItem& it : index.items()) out->insert(it.path);
    for (const AssetFolder& f : index.folders()) if (!f.path.empty()) out->insert(f.path);
    st.paths_rebuilds = index.rebuilds();
    st.cached_paths = out;
    return out;
}

std::optional<TextKind> text_kind(std::string_view path) {
    if (path.ends_with(".json") || path.ends_with(".prefab")) return TextKind::Data;
    if (path.ends_with(".xml")) return TextKind::Markup;
    if (path.ends_with(".uss")) return TextKind::Style;
    for (const std::string_view end : {".cs", ".cpp", ".cc", ".cxx", ".c", ".hpp", ".hh", ".h", ".inl", ".py"}) if (path.ends_with(end)) return TextKind::Code;
    return std::nullopt;
}

std::optional<ParseMode> parse_mode(std::string_view path) {
    const std::optional<TextKind> kind = text_kind(path);
    if (!kind) return std::nullopt;
    switch (*kind) {
        case TextKind::Data: return ParseMode::Data;
        case TextKind::Markup: return ParseMode::Markup;
        case TextKind::Style: return ParseMode::Style;
        case TextKind::Code: return path.ends_with(".py") ? ParseMode::CodePython : ParseMode::Code;
    }
    return std::nullopt;
}

namespace {
struct WalkedFile {
    std::string path;
    platform::FileInfo info;
    platform::FileIdentity id;
    bool has_id = false;
    ParseMode mode = ParseMode::Data;
};

bool in_scope(std::string_view path, const std::vector<std::string>& folders) {
    return folders.empty() || std::any_of(folders.begin(), folders.end(), [&](const std::string& f) { return inside(path, f); });
}

void walk_project(const std::string& project, const SearchScope& scope, std::vector<WalkedFile>& files, std::vector<FileRefs>& problems, const std::function<bool()>& stopped) {
    files.clear();
    problems.clear();
    const std::vector<std::string>& folders = scope.folders;
    const bool scoped = !folders.empty();
    const auto unread = [&](const std::string& path, const char* why) { FileRefs& f = problems.emplace_back(); f.path = path; f.problem = why; };
    const std::function<void(const std::string&, int)> walk = [&](const std::string& folder, int depth) {
        std::vector<platform::FileInfo> entries;
        if (depth > 32) { unread(folder, "lies too deep to be searched"); return; }
        if (!platform::list_directory(folder.empty() ? project : platform::join(project, folder), entries)) { unread(folder, "cannot be listed"); return; }
        for (const platform::FileInfo& e : entries) {
            if (stopped()) return;
            const std::string path = folder.empty() ? e.name : folder + "/" + e.name;
            if (path == scope.left_out) continue;
            if (scoped && e.link) unread(path, "is a link, which the look does not follow");
            if (e.link || (!scoped && e.name.starts_with('.'))) continue;
            if (e.directory) { if (scoped || (e.name != "bin" && e.name != "obj" && e.name != "node_modules" && (depth > 0 || (e.name != "cache" && e.name != "build")))) walk(path, depth + 1); continue; }
            if (path == "project.json" || path == "assets.manifest.json") continue;
            if (const std::optional<ParseMode> mode = parse_mode(path)) {
                platform::FileIdentity id;
                const bool has_id = platform::file_identity(platform::join(project, path), id);
                files.push_back({path, e, id, has_id, *mode});
            }
        }
    };
    if (!scoped) walk({}, 0);
    for (const std::string& f : folders) if (std::none_of(folders.begin(), folders.end(), [&](const std::string& other) { return inside(f, other); })) walk(f, 1);
    std::sort(files.begin(), files.end(), [](const WalkedFile& a, const WalkedFile& b) { return a.path < b.path; });
}

bool stamps_equal(const std::vector<WalkedFile>& a, const std::vector<WalkedFile>& b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].path != b[i].path || a[i].has_id != b[i].has_id || a[i].info.size != b[i].info.size || a[i].info.modified_ns != b[i].info.modified_ns) return false;
        if (a[i].has_id && !(a[i].id == b[i].id)) return false;
    }
    return true;
}
}  // namespace

void search_texts(const std::string& project, const std::shared_ptr<TextSearchCache>& cache, const CachedLook& look, core::Work& work, SearchOutcome& out, const SearchScope& scope) {
    out = {};
    const std::int64_t t0_ns = platform::monotonic_ns();
    const std::function<bool()> stopped = [&] { return work.cancelled() || (scope.stop != nullptr && scope.stop->load(std::memory_order_acquire)) || (scope.deadline_ns != 0 && platform::monotonic_ns() > scope.deadline_ns); };
    TextSearchStats totals;
    bool whole = false;
    std::function<void(std::size_t, std::size_t)> mid_hook;
    if (cache != nullptr) {
        const std::lock_guard lock(cache->mutex);
        mid_hook = cache->mid_hook;
    }

    for (int attempt = 0; attempt < kMaxSearchAttempts && !stopped(); ++attempt) {
        out.files.clear();
        out.project_json.reset();
        out.project_json_problem.clear();
        out.changed_during_search = false;

        // Probe the volume clock before listing so a coarse volume truncates the floor to before walk1.
        const std::int64_t walk_start_ns = platform::wall_ns();
        std::int64_t clock_ns = 0;
        const std::string cache_dir = platform::join(project, "cache");
        const bool have_clock = platform::is_directory(cache_dir) && assets::volume_clock_ns(cache_dir, clock_ns);

        std::vector<WalkedFile> walk1;
        std::vector<FileRefs> dir_problems;
        work.step("Listing the project's files");
        walk_project(project, scope, walk1, dir_problems, stopped);
        if (stopped()) break;

        const std::string proj_full = platform::join(project, "project.json");
        platform::FileIdentity proj1;
        const bool proj1_ok = platform::file_identity(proj_full, proj1);

        struct Plan {
            bool stamp_hit = false;
            bool had_prior = false;
            bool readable = false;
            bool updated = false;
            bool newly_parsed = false;
            platform::FileIdentity prior_id;
            core::ContentHash hash;
            std::shared_ptr<const ParsedFile> parsed;
        };
        std::vector<Plan> plans(walk1.size());
        if (cache != nullptr) {
            const std::lock_guard lock(cache->mutex);
            for (std::size_t i = 0; i < walk1.size(); ++i) {
                const auto it = cache->by_path.find(walk1[i].path);
                if (it == cache->by_path.end()) continue;
                plans[i].had_prior = true;
                plans[i].prior_id = it->second.id;
                if (it->second.mode != walk1[i].mode || !walk1[i].has_id || !(it->second.id == walk1[i].id)) continue;
                if (assets::stamp_verdict(walk1[i].info, it->second.id.size, it->second.id.modified_ns, it->second.settled, it->second.id.changed_ns) != assets::StampVerdict::Same) continue;
                const auto hit = cache->by_hash.find(ParsedKey{it->second.hash, walk1[i].mode});
                if (hit == cache->by_hash.end()) continue;
                plans[i].stamp_hit = true;
                plans[i].readable = true;
                plans[i].hash = it->second.hash;
                plans[i].parsed = hit->second;
            }
        }

        struct Shared {
            const std::string& project;
            const std::shared_ptr<TextSearchCache>& cache;
            const CachedLook& look;
            core::Work& work;
            const std::function<bool()>& stopped;
            const std::vector<WalkedFile>& files;
            std::vector<Plan>& plans;
            std::vector<FileRefs> found;
            std::atomic<std::size_t> next{0}, done{0};
            std::atomic<std::uint64_t> files_read{0}, stamp_hits{0}, hash_hits{0};
        } shared{project, cache, look, work, stopped, walk1, plans, std::vector<FileRefs>(walk1.size())};

        work.step(scope.step, 0, walk1.size());
        const auto run = [](void* p) {
            Shared& x = *static_cast<Shared*>(p);
            for (std::size_t i = x.next.fetch_add(1); i < x.files.size() && !x.stopped(); i = x.next.fetch_add(1)) {
                const WalkedFile& wf = x.files[i];
                Plan& pl = x.plans[i];
                FileRefs& f = x.found[i];
                f.path = wf.path;
                const auto load_and_parse = [&](std::string& text) -> bool {
                    x.files_read.fetch_add(1, std::memory_order_relaxed);
                    if (!platform::read_text(platform::join(x.project, wf.path), text)) {
                        f.problem = "cannot be read";
                        pl.readable = false;
                        return false;
                    }
                    pl.readable = true;
                    pl.hash = core::content_hash(text);
                    f.hash = pl.hash;
                    std::shared_ptr<const ParsedFile> cached;
                    if (x.cache != nullptr) {
                        const std::lock_guard lock(x.cache->mutex);
                        if (const auto hit = x.cache->by_hash.find(ParsedKey{pl.hash, wf.mode}); hit != x.cache->by_hash.end()) cached = hit->second;
                    }
                    if (cached != nullptr) {
                        pl.parsed = std::move(cached);
                        x.hash_hits.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        pl.parsed = parse_text_file(wf.mode, text);
                        pl.newly_parsed = true;
                    }
                    pl.updated = true;
                    return true;
                };
                if (pl.stamp_hit) {
                    x.stamp_hits.fetch_add(1, std::memory_order_relaxed);
                    f.hash = pl.hash;
                    if (!x.look(wf.path, *pl.parsed, pl.hash, nullptr, f)) {
                        std::string text;
                        if (load_and_parse(text)) (void)x.look(wf.path, *pl.parsed, pl.hash, &text, f);
                    }
                } else {
                    std::string text;
                    if (load_and_parse(text)) (void)x.look(wf.path, *pl.parsed, pl.hash, &text, f);
                }
                x.work.advance(x.done.fetch_add(1) + 1);
            }
        };
        const std::size_t worker_count = walk1.empty() ? 0 : std::min<std::size_t>({std::max<std::size_t>(1, scope.threads), platform::usable_threads(), walk1.size() / 16 + 1}) - 1;
        std::vector<platform::ThreadHandle> threads(worker_count);
        std::size_t started = 0;
        while (started < threads.size() && platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, run, &shared, threads[started])) ++started;
        run(&shared);
        for (std::size_t i = 0; i < started; ++i) platform::join_thread(threads[i]);

        totals.files_scanned += walk1.size();
        totals.files_read += shared.files_read.load(std::memory_order_relaxed);
        totals.stamp_hits += shared.stamp_hits.load(std::memory_order_relaxed);
        totals.hash_hits += shared.hash_hits.load(std::memory_order_relaxed);

        core::ContentHash proj_hash1;
        if (std::string text; platform::read_text(proj_full, text)) {
            proj_hash1 = core::content_hash(text);
            out.project_json = std::move(text);
        } else {
            out.project_json_problem = "cannot be read";
        }

        if (attempt == 0 && mid_hook && !stopped()) mid_hook(walk1.size(), walk1.size());
        if (stopped()) break;

        // Recheck file identities and re-hash files written within kStampSettleNs of the search window.
        std::vector<WalkedFile> walk2;
        std::vector<FileRefs> check_problems;
        walk_project(project, scope, walk2, check_problems, stopped);
        if (stopped()) break;
        platform::FileIdentity proj2;
        const bool proj2_ok = platform::file_identity(proj_full, proj2);
        const std::int64_t check_floor_ns = (have_clock ? std::min(walk_start_ns, clock_ns) : walk_start_ns) - assets::kStampSettleNs;
        bool consistent = (proj1_ok == proj2_ok) && (!proj1_ok || proj1 == proj2) &&
                          dir_problems.size() == check_problems.size() && stamps_equal(walk1, walk2);
        if (consistent && proj2_ok && proj2.modified_ns >= check_floor_ns) {
            std::string fresh;
            if (!platform::read_text(proj_full, fresh) || core::content_hash(fresh) != proj_hash1) consistent = false;
        }
        for (std::size_t i = 0; consistent && i < walk2.size(); ++i) {
            if (walk2[i].info.modified_ns < check_floor_ns || !plans[i].readable) continue;
            std::string fresh;
            if (!platform::read_text(platform::join(project, walk2[i].path), fresh) || core::content_hash(fresh) != plans[i].hash) {
                consistent = false;
                if (cache != nullptr) {
                    const std::lock_guard lock(cache->mutex);
                    cache->by_path.erase(walk2[i].path);
                }
            }
        }
        if (consistent) {
            whole = true;
            // Commit verified entries to the cache only after consistency held, matching Database's settle rule.
            if (cache != nullptr && !stopped()) {
                const std::lock_guard lock(cache->mutex);
                std::unordered_set<std::string_view> present;
                present.reserve(walk1.size());
                for (std::size_t i = 0; i < walk1.size(); ++i) {
                    present.insert(walk1[i].path);
                    const Plan& pl = plans[i];
                    if (!pl.updated || !pl.readable || pl.parsed == nullptr || !walk1[i].has_id) continue;
                    const bool stamp_changed = pl.had_prior && !(pl.prior_id == walk1[i].id);
                    const std::int64_t mtime = walk1[i].id.modified_ns;
                    const bool settled = attempt == 0 && !stamp_changed && have_clock && walk_start_ns > mtime &&
                                         (walk_start_ns - mtime > assets::kStampSettleNs) && assets::stamp_settles(mtime, clock_ns);
                    cache->by_path[walk1[i].path] = FileStamp{walk1[i].id, settled, pl.hash, walk1[i].mode};
                    if (pl.newly_parsed) cache->by_hash.emplace(ParsedKey{pl.hash, walk1[i].mode}, pl.parsed);
                }
                for (auto it = cache->by_path.begin(); it != cache->by_path.end();) {
                    if (!present.contains(it->first) && in_scope(it->first, scope.folders)) it = cache->by_path.erase(it); else ++it;
                }
                if (cache->by_hash.size() > cache->by_path.size() * 2 + 1024) {
                    std::unordered_set<ParsedKey, ParsedKeyHash> live;
                    live.reserve(cache->by_path.size());
                    for (const auto& [path, st] : cache->by_path) live.insert(ParsedKey{st.hash, st.mode});
                    for (auto it = cache->by_hash.begin(); it != cache->by_hash.end();) {
                        if (!live.contains(it->first)) it = cache->by_hash.erase(it); else ++it;
                    }
                }
            }
            const auto fold = [&](std::uint64_t part) { out.digest = core::hash_combine(out.digest, part); };
            for (std::size_t i = 0; i < walk1.size(); ++i) {
                fold(core::fnv1a64(walk1[i].path));
                fold(plans[i].readable ? plans[i].hash.high : 0);
                fold(plans[i].readable ? plans[i].hash.low : 0);
            }
            for (const FileRefs& f : dir_problems) fold(core::fnv1a64(f.path));
            fold(proj_hash1.high);
            fold(proj_hash1.low);
            out.files = std::move(dir_problems);
            for (FileRefs& f : shared.found) if (!f.empty()) out.files.push_back(std::move(f));
            std::sort(out.files.begin(), out.files.end(), [](const FileRefs& a, const FileRefs& b) { return a.path < b.path; });
            break;
        }
        if (attempt + 1 < kMaxSearchAttempts) {
            ++totals.retries;
            continue;
        }
        out.changed_during_search = true;
    }

    out.out_of_time = !whole && !out.changed_during_search && !work.cancelled();
    totals.duration_ms = static_cast<double>(platform::monotonic_ns() - t0_ns) / 1e6;
    out.stats = totals;
    if (cache != nullptr) {
        const std::lock_guard lock(cache->mutex);
        cache->last_stats = totals;
    }
}

// The document a file below scenes/ or prefabs/ belongs to: the folder that holds its objects.
std::string document_of(const std::string& path) { const std::size_t objects = path.find("/objects/"); return objects != std::string::npos ? path.substr(0, objects) : parent_of(path); }
std::string document_user_path(Session& s, const OpenDocument& d) {
    std::string folder, err;
    if (s.project() != nullptr && s.project()->scene_relative(d.name, folder, err)) return folder;
    return "scenes/" + d.name;
}
bool scene_file(std::string_view path) { return path.starts_with("scenes/") || path.starts_with("prefabs/"); }

std::string resolved_in(const std::string& folder, std::string_view ref) {
    std::string path = folder;
    while (!ref.empty()) {
        const std::size_t slash = ref.find('/');
        const std::string_view part = ref.substr(0, slash);
        if (part == "..") { if (path.empty()) return {}; path = parent_of(path); }
        else if (!part.empty() && part != ".") path = below(path, std::string(part));
        ref = slash == std::string_view::npos ? std::string_view() : ref.substr(slash + 1);
    }
    return path;
}

void each_string(std::string_view text, const std::function<void(std::string_view)>& visit, bool single) {
    const std::string_view quotes = single ? std::string_view("\"'") : std::string_view("\"");
    for (std::size_t at = text.find_first_of(quotes); at != std::string_view::npos; at = text.find_first_of(quotes, at + 1)) {
        const char quote = text[at];
        std::size_t end = at + 1;
        bool escaped = false;
        for (; end < text.size() && text[end] != quote && text[end] != '\n'; ++end) if (text[end] == '\\') { escaped = true; ++end; }
        if (end >= text.size()) return;
        if (text[end] == quote) {
            Value v;
            core::json::ParseError error;
            const std::string_view inner = text.substr(at + 1, end - at - 1);
            if (!escaped) visit(inner);
            else if (core::json::parse("\"" + std::string(inner) + "\"", v, error) && v.type() == Type::String) visit(v.as_string());
        }
        at = end;
    }
}
std::string decoded(std::string text) {
    for (const auto& [code, plain] : {std::pair<std::string_view, std::string_view>{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}})
        for (std::size_t at = text.find(code); at != std::string::npos; at = text.find(code, at + plain.size())) text.replace(at, code.size(), plain);
    return text;
}
}  // namespace text_refs

namespace {
using namespace text_refs;

constexpr CommandParam kReveal[] = {{"path", "string", "the asset or folder, relative to assets/ (default: the assets folder)", false}};
CommandResult asset_reveal(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::string path = a.str("path"), full = s.assets()->assets_dir(), error;
    while (path.ends_with('/')) path.pop_back();
    if (!path.empty() && !asset_full(s, path, full, error)) return CommandResult::fail(error);
    if (start_tool(s, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {full}}, error) == 0) return CommandResult::fail(error);
    return CommandResult::success();
}

constexpr CommandParam kPaths[] = {{"paths", "array", "the assets and folders, relative to assets/", false}, {"path", "string", "one asset or folder instead of paths", false}};
CommandResult asset_users_command(Session& s, const CommandArgs& a) {
    if (s.assets() == nullptr) return CommandResult::fail("no asset database");
    std::vector<std::string> paths;
    std::string error;
    if (!read_paths(s, a, paths, error)) return CommandResult::fail(error);
    const AssetUsers users = asset_users(s, paths);
    if (!users.error.empty()) return CommandResult::fail(users.error);
    Array out, unchecked;
    for (const AssetUser& u : users.users) out.emplace_back(Value(Object{{"asset", Value(u.asset)}, {"user", Value(u.user)}}));
    for (const UncheckedFile& f : users.unchecked) unchecked.emplace_back(Value(Object{{"file", Value(f.path)}, {"why", Value(f.why)}}));
    return CommandResult::success(Value(Object{{"users", Value(std::move(out))}, {"unchecked", Value(std::move(unchecked))}}));
}

JAGE_EDITOR_COMMAND("asset.reveal", "Show in File Manager", "Asset", "", "selects an asset or a folder in Finder or Explorer", kReveal, &asset_reveal, true, false, false, None);
JAGE_EDITOR_COMMAND("asset.users", "Find References", "Asset", "", "lists the scenes, prefabs, assets, settings and code that use the given assets or a folder's content, and the files nobody could read", kPaths, &asset_users_command, true, false, false, None);

// What a search for users looks for, as values any thread can read.
struct Sought {
    std::set<std::string, std::less<>> own;
    std::unordered_map<std::uint64_t, std::string> by_id;
    std::map<std::string, std::string, std::less<>> keys;  // Resources keys
    void match_path(std::string_view inner, std::set<std::string>& out) const {
        if (const std::size_t colon = inner.find(':'); colon != std::string_view::npos && colon < inner.find('/')) inner.remove_prefix(colon + 1);
        if (inner.starts_with("assets/")) inner.remove_prefix(7);
        inner = inner.substr(0, inner.find('#'));
        if (const auto it = own.find(inner); it != own.end()) out.insert(*it);
    }
    void ids_text(std::string_view text, std::set<std::string>& out) const {
        const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
        for (std::size_t i = 0; i < text.size();) {
            if (!hex(text[i])) { ++i; continue; }
            std::size_t end = i;
            while (end < text.size() && hex(text[end])) ++end;
            if (end - i == 16) if (const auto it = by_id.find(assets::AssetId::parse(text.substr(i, 16)).value); it != by_id.end()) out.insert(it->second);
            i = end;
        }
    }
    void paths_text(std::string_view text, std::set<std::string>& out, bool single = false) const {
        each_string(text, [&](std::string_view inner) { match_path(inner, out); }, single);
    }
    void look_parsed(const std::string& path, const ParsedFile& parsed, FileRefs& f) const {
        const std::string inner = path.starts_with("assets/") ? path.substr(7) : std::string();
        if (!inner.empty() && own.contains(inner)) return;
        const std::optional<TextKind> kind = text_kind(path);
        if (kind == TextKind::Markup || kind == TextKind::Style) {
            if (inner.empty()) return;
            const std::string folder = parent_of(inner);
            for (const std::string& link : parsed.raw_links) {
                const std::string target = link.starts_with("asset:") ? link.substr(6) : resolved_in(folder, link);
                if (own.contains(target)) f.uses.insert(target);
            }
            return;
        }
        for (const std::uint64_t id : parsed.ids) if (const auto it = by_id.find(id); it != by_id.end()) f.uses.insert(it->second);
        const bool code_resources = kind == TextKind::Code && !keys.empty() && parsed.has_resources;
        const bool atlas = path.ends_with(".spriteatlas.json");
        for (const std::string& s : parsed.strings) {
            match_path(s, f.uses);
            if (code_resources) if (const auto it = keys.find(s); it != keys.end()) f.uses.insert(it->second);
            if (atlas && !s.empty())
                for (auto it = own.lower_bound(s); it != own.end() && it->starts_with(s); ++it) if (inside(*it, s)) f.uses.insert(*it);
        }
    }
};

std::shared_ptr<const Sought> sought(Session& s, const std::vector<std::string>& paths) {
    auto out = std::make_shared<Sought>();
    const AssetIndex& index = asset_index(s);
    for (const AssetItem& it : index.items()) for (const std::string& p : paths) if (it.path == p || inside(it.path, p)) out->own.insert(it.path);
    const auto manifest = s.assets()->manifest_snapshot();
    for (const std::string& path : out->own) {
        if (std::string key = assets::resource_key(path); !key.empty()) out->keys.emplace(std::move(key), path);
        const assets::ManifestEntry* e = manifest->find_path(path);
        if (e == nullptr) continue;
        out->by_id.emplace(e->id.value, path);
        for (const assets::SubAsset& sub : e->subassets) out->by_id.emplace(sub.id.value, path);
        for (const assets::SubAssetAlias& alias : e->aliases) out->by_id.emplace(alias.id.value, path);
    }
    return out;
}

struct WorkerUsers {
    SearchOutcome outcome;
    std::set<std::pair<std::string, std::string>> found;
    std::vector<UncheckedFile> unchecked;
};

// Merges worker-gathered references with live dirty open documents on the window thread.
AssetUsers finish_users(Session& s, const Sought& want, const WorkerUsers& w) {
    AssetUsers out;
    if (w.outcome.changed_during_search) {
        out.error = "files in the project changed during the search: do it again";
        return out;
    }
    std::set<std::pair<std::string, std::string>> found = w.found;
    out.unchecked = w.unchecked;
    const auto text = [&](const std::string& t, const std::string& user) {
        std::set<std::string> uses;
        want.ids_text(t, uses);
        want.paths_text(t, uses);
        for (const std::string& asset : uses) found.emplace(asset, user);
    };
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (!d->dirty) continue;
        const std::string user = document_user_path(s, *d);
        for (const auto& [name, v] : d->doc->singletons()) text(core::json::write(v), user);
        for (const scene::LocalId id : d->doc->roots()) text(core::json::write(d->doc->entity_json(id)), user);
    }
    for (const auto& [asset, user] : found) out.users.push_back({asset, user});
    return out;
}
}  // namespace

TextSearchStats last_text_search_stats(Session& s) {
    const std::shared_ptr<TextSearchCache> cache = text_search_cache(s);
    const std::lock_guard lock(cache->mutex);
    return cache->last_stats;
}



void find_asset_users(Session& s, const std::vector<std::string>& paths, bool beside, std::function<void(Session&, const AssetUsers&)> then) {
    if (s.assets() == nullptr) { then(s, {}); return; }
    const std::shared_ptr<const Sought> want = sought(s, paths);
    if (want->own.empty()) { then(s, {}); return; }
    const std::shared_ptr<TextSearchCache> cache = text_search_cache(s);
    const auto manifest = s.assets()->manifest_snapshot();
    // Snapshot only records with dependencies before leaving the window thread so the worker touches no session state.
    auto deps = std::make_shared<std::vector<std::pair<std::string, std::vector<std::string>>>>();
    for (const assets::AssetRecord& r : s.assets()->records())
        if (!r.dependencies.empty() && !want->own.contains(r.path)) deps->emplace_back(r.path, r.dependencies);
    const auto result = std::make_shared<WorkerUsers>();
    const auto look = [want, cache, manifest, deps, result, project = std::string(s.project_folder())](core::Work& work) {
        search_texts(project, cache, [&](const std::string& path, const ParsedFile& parsed, const core::ContentHash&, const std::string*, FileRefs& f) {
            want->look_parsed(path, parsed, f);
            return true;
        }, work, result->outcome);
        if (work.cancelled() || result->outcome.changed_during_search) return;
        const auto add = [&](const std::set<std::string>& uses, const std::string& user) { for (const std::string& asset : uses) result->found.emplace(asset, user); };
        for (const FileRefs& f : result->outcome.files) {
            if (!f.problem.empty()) result->unchecked.push_back({f.path.empty() ? std::string("the project's folder") : f.path, f.problem});
            add(f.uses, scene_file(f.path) ? document_of(f.path) : f.path);
        }
        const auto scan_text = [&](const std::string& t, const std::string& user) { std::set<std::string> uses; want->ids_text(t, uses); want->paths_text(t, uses); add(uses, user); };
        if (result->outcome.project_json) scan_text(*result->outcome.project_json, "project.json");
        else if (!result->outcome.project_json_problem.empty()) result->unchecked.push_back({"project.json", result->outcome.project_json_problem});
        for (const assets::ManifestEntry& e : manifest->entries())
            if (!e.settings.is_null() && !want->own.contains(e.path)) scan_text(core::json::write(e.settings), "assets/" + e.path);
        for (const auto& [path, list] : *deps)
            for (const std::string& d : list) if (want->own.contains(d)) result->found.emplace(d, "assets/" + path);
    };
    const auto end = [want, result, then](Session& in, bool cancelled) {
        if (!cancelled) { then(in, finish_users(in, *want, *result)); return; }
        AssetUsers none;
        none.cancelled = true;
        then(in, none);
    };
    std::string error;
    if (beside) {
        if (!s.look_beside_frame("Find References", look, end, error)) {
            s.log(core::Severity::Warning, "assets", error);
            AssetUsers failed;
            failed.error = std::move(error);
            then(s, failed);
        }
        return;
    }
    core::Work work("Find References");
    look(work);
    end(s, false);
}

AssetUsers asset_users(Session& s, const std::vector<std::string>& paths) {
    AssetUsers out;
    find_asset_users(s, paths, false, [&](Session&, const AssetUsers& found) { out = found; });
    return out;
}

}  // namespace jage::editor
