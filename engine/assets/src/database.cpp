#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <ranges>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "intermediate.hpp"
#include "standing.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/mutex_end.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/thread.hpp"

#include "set_writes.hpp"

namespace jage::assets {

namespace {
constexpr std::string_view kNoImporter = "no importer for this file type", kUnread = "cannot read the source";
constexpr const char* kRespelled = "source missing: a file is there whose path differs from this one in letter case or Unicode form only";
constexpr std::size_t kMostWaiting = 1024;  // imports a pass that must not wait keeps queued
std::vector<Importer>& registry() { static std::vector<Importer> r; return r; }
std::string lower_ext(std::string_view path) {
    std::string e(platform::extension(path));
    for (char& c : e) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return e;
}
constexpr std::string_view kDefaultIgnored[] = {"*~", "*.bak", "*.orig", "*.rej", "*.tmp", "*.swp", "*.meta", "Thumbs.db", "desktop.ini", "*.psd", "*.blend", "*.blend1"};
bool glob(std::string_view pattern, std::string_view text) noexcept {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || (pattern[p] != '*' && fold(pattern[p]) == fold(text[t])))) { ++p; ++t; }
        else if (p < pattern.size() && pattern[p] == '*') { star = p++; mark = t; }
        else if (star != std::string_view::npos) { p = star + 1; t = ++mark; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}
bool ignored(const std::vector<std::string>* patterns, std::string_view relative) noexcept {
    if (patterns == nullptr) return false;
    for (const std::string& pattern : *patterns) if (ignore_matches(pattern, relative)) return true;
    return false;
}
// A listed link is followed only when it resolves inside the project; `prefix` makes `rel` project-relative.
void list_recursive(const platform::ResolvedRoot& project, std::string_view prefix, const std::string& dir, const std::string& rel, std::vector<std::pair<std::string, platform::FileInfo>>& out, const std::vector<std::string>* ignore = nullptr, std::span<const GamePackage> packages = {}, std::vector<std::string>* folders = nullptr) {
    std::vector<platform::FileInfo> entries;
    (void)platform::list_directory(dir, entries);  // of one that breaks off, what was read
    for (platform::FileInfo& fi : entries) {
        if (fi.name.empty() || fi.name[0] == '.') continue;  // dot files are settings (.licence, .ignore) or OS noise
        const std::string r = rel.empty() ? fi.name : rel + "/" + fi.name;
        if (std::string full, error; fi.link && !project.inside(std::string(prefix) + r, full, error)) continue;
        if (fi.directory) {
            if (package_for(packages, r + "/") != nullptr) continue;
            if (folders != nullptr && !ignored(ignore, r)) folders->push_back(r);
            list_recursive(project, prefix, platform::join(dir, fi.name), r, out, ignore, packages, folders);
        }
        else if (!ignored(ignore, r)) out.emplace_back(r, std::move(fi));
    }
}
// A name the import renamed stays an alias of its new name while that exists (manual 10, "Renamed sub-assets").
void keep_aliases(ManifestEntry& e, const std::vector<SubAsset>& before, const std::vector<std::pair<std::string, std::string>>& renamed) {
    auto current = [&](std::string_view n) { return std::ranges::any_of(e.subassets, [&](const SubAsset& s) { return s.name == n; }); };
    std::vector<SubAssetAlias> kept;
    for (const SubAssetAlias& a : e.aliases) if (a.of.empty() || (!current(a.name) && current(a.of))) kept.push_back(a);
    // the first sub-asset of an old name is the one its id reached
    for (const auto& [old_name, new_name] : renamed) {
        if (current(old_name) || !current(new_name) || std::ranges::none_of(before, [&](const SubAsset& s) { return s.name == old_name; })) continue;
        if (std::ranges::none_of(kept, [&](const SubAssetAlias& a) { return a.name == old_name; })) kept.push_back(SubAssetAlias{old_name, AssetId::sub(e.id, old_name), new_name});
    }
    e.aliases = std::move(kept);
}
}  // namespace

std::string AssetRequester::describe() const {
    switch (kind) {
        case Kind::Unknown: return {};
        case Kind::Component: {
            std::string out;
            if (!document.empty()) { out += document; out += ' '; }
            if (!entity.empty()) { out += "entity "; out += entity; out += ' '; }
            if (!component.empty()) out += component;
            if (!field.empty()) {
                if (!component.empty()) out += '.';
                out += field;
            }
            return out;
        }
        case Kind::Material: {
            std::string out = "material ";
            out += document.empty() ? std::string_view("unknown") : document;
            if (!field.empty()) { out += " slot "; out += field; }
            return out;
        }
        case Kind::Script: {
            std::string out = "script";
            if (!field.empty()) { out += ' '; out += field; }
            return out;
        }
        case Kind::Engine: {
            std::string out = "engine ";
            out += document.empty() ? std::string_view("unknown") : document;
            if (!field.empty()) { out += ' '; out += field; }
            return out;
        }
    }
    return {};
}

namespace {
bool matches_any_id(std::string_view text, const std::vector<AssetId>& targets) noexcept {
    if (text.size() != 16) return false;
    const AssetId parsed = AssetId::parse(text);
    if (!parsed.valid()) return false;
    for (const AssetId t : targets) if (t == parsed) return true;
    return false;
}

void walk_json_refs(const core::json::Value& v, const std::vector<AssetId>& targets, const std::string& prefix,
                    std::string_view kind, std::string_view file, const std::string& entity_prefix, std::vector<AssetReference>& out) {
    switch (v.type()) {
        case core::json::Type::String:
            if (matches_any_id(v.as_string(), targets)) {
                out.push_back(AssetReference{std::string(kind), std::string(file), entity_prefix + prefix});
            }
            return;
        case core::json::Type::Array: {
            const auto& arr = v.as_array();
            for (std::size_t i = 0; i < arr.size(); ++i)
                walk_json_refs(arr[i], targets, prefix + "[" + std::to_string(i) + "]", kind, file, entity_prefix, out);
            return;
        }
        case core::json::Type::Object: {
            for (const auto& [k, child] : v.as_object()) {
                const std::string next = prefix.empty() ? k : prefix + "." + k;
                walk_json_refs(child, targets, next, kind, file, entity_prefix, out);
            }
            return;
        }
        default: return;
    }
}

void scan_binary_refs(std::span<const std::uint8_t> bytes, const std::vector<AssetId>& targets,
                      std::string_view kind, std::string_view file, std::vector<AssetReference>& out) {
    if (bytes.size() < 8) return;
    for (const AssetId target : targets) {
        std::uint8_t le[8], be[8];
        for (std::size_t i = 0; i < 8; ++i) {
            le[i] = static_cast<std::uint8_t>((target.value >> (i * 8)) & 0xFFu);
            be[7 - i] = le[i];
        }
        const std::string hex = target.str();
        std::size_t le_first = std::string::npos, le_count = 0;
        std::size_t be_first = std::string::npos, be_count = 0;
        std::size_t hex_first = std::string::npos, hex_count = 0;
        for (std::size_t i = 0; i + 8 <= bytes.size(); ++i) {
            if (std::memcmp(bytes.data() + i, le, 8) == 0) { if (le_first == std::string::npos) le_first = i; ++le_count; }
            if (std::memcmp(bytes.data() + i, be, 8) == 0) { if (be_first == std::string::npos) be_first = i; ++be_count; }
            if (i + 16 <= bytes.size()) {
                bool eq = true;
                for (std::size_t j = 0; j < 16; ++j) {
                    const char c = fold(static_cast<char>(bytes[i + j]));
                    if (c != hex[j]) { eq = false; break; }
                }
                if (eq) { if (hex_first == std::string::npos) hex_first = i; ++hex_count; }
            }
        }
        auto emit_match = [&](const char* enc, std::size_t first, std::size_t count) {
            if (count == 0) return;
            std::string loc = std::string(enc) + " at offset " + std::to_string(first);
            if (count > 1) loc += " (" + std::to_string(count) + " matches)";
            out.push_back(AssetReference{std::string(kind), std::string(file), std::move(loc)});
        };
        emit_match("uint64-le", le_first, le_count);
        if (std::memcmp(le, be, 8) != 0) emit_match("uint64-be", be_first, be_count);
        emit_match("hex", hex_first, hex_count);
    }
}
}  // namespace

std::vector<AssetReference> find_asset_references(Database& db, AssetId id) {
    std::vector<AssetReference> out;
    if (!id.valid()) return out;
    db.ensure_indexed();
    const auto manifest_ptr = db.manifest_snapshot();
    const Manifest& manifest = *manifest_ptr;
    const AssetId resolved = manifest.resolve(id);
    std::vector<AssetId> targets{id};
    if (resolved != id) targets.push_back(resolved);
    if (const ManifestEntry* e = manifest.find(resolved)) {
        out.push_back(AssetReference{"manifest", "assets.manifest.json", e->path + (e->missing ? " (missing)" : "")});
    }
    for (const ManifestEntry& e : manifest.entries()) {
        for (const SubAsset& s : e.subassets)
            if (s.id == resolved) out.push_back(AssetReference{"subasset", "assets.manifest.json", e.path + " (" + s.name + ")"});
        for (const SubAssetAlias& a : e.aliases) {
            const AssetId target = a.of.empty() ? e.id : AssetId::sub(e.id, a.of);
            if (a.id == id || target == resolved) {
                if (std::find(targets.begin(), targets.end(), a.id) == targets.end()) targets.push_back(a.id);
                out.push_back(AssetReference{"alias", "assets.manifest.json", e.path + " (" + a.name + " -> " + a.of + ")"});
            }
        }
    }
    constexpr std::uint64_t kMaxScanBytes = std::uint64_t{128} << 20;
    // cache/ is a root of its own that may lie on another disk (manual 28); the rest is checked below the project
    auto place = [&](const std::string& rel, std::string& full) {
        if (rel.starts_with("cache/")) { full = platform::join(db.root(), rel); return true; }
        std::string error;
        return db.project().inside(rel, full, error);
    };
    auto scan_file = [&](std::string_view kind, const std::string& rel) {
        std::string full;
        if (!place(rel, full)) return;
        if (rel.ends_with(".json")) {
            std::string text;
            core::json::Value v;
            core::json::ParseError perr;
            if (platform::read_text(full, text) && core::json::parse(text, v, perr)) {
                std::string entity_prefix;
                if ((kind == "scene" || kind == "prefab") && rel.find("/objects/") != std::string::npos && v.type() == core::json::Type::Object) {
                    const core::json::Value* ename = v.find("name");
                    const core::json::Value* eid = v.find("id");
                    if (ename != nullptr && ename->type() == core::json::Type::String && !ename->as_string().empty()) entity_prefix = "entity " + ename->as_string() + " ";
                    else if (eid != nullptr && eid->type() == core::json::Type::String && !eid->as_string().empty()) entity_prefix = "entity " + eid->as_string() + " ";
                }
                walk_json_refs(v, targets, {}, kind, rel, entity_prefix, out);
                return;
            }
        }
        std::vector<std::uint8_t> bytes;
        if (platform::read_file_bounded(full, kMaxScanBytes, bytes)) scan_binary_refs(bytes, targets, kind == "cache" ? "binary" : kind, rel, out);
    };
    if (std::string full; place("project.json", full) && platform::exists(full)) scan_file("project", "project.json");
    for (const auto& [folder, kind] : {std::pair<const char*, const char*>{"scenes", "scene"}, {"prefabs", "prefab"}, {"assets", "asset"},
                                       {"cache/streaming", "binary"}, {"cache/baked", "binary"}, {"cache/hlod", "binary"},
                                       {"cache/impostors", "binary"}, {"cache/intermediate", "binary"}}) {
        std::vector<std::pair<std::string, platform::FileInfo>> found;
        if (std::string dir; place(folder, dir)) list_recursive(db.project(), {}, dir, folder, found);
        for (const auto& [rel, fi] : found) scan_file(kind, rel);
    }
    std::sort(out.begin(), out.end(), [](const AssetReference& a, const AssetReference& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.file != b.file) return a.file < b.file;
        return a.location < b.location;
    });
    out.erase(std::unique(out.begin(), out.end(), [](const AssetReference& a, const AssetReference& b) {
        return a.kind == b.kind && a.file == b.file && a.location == b.location;
    }), out.end());
    return out;
}

std::vector<AliasedReference> aliased_references(Database& db) {
    std::vector<AliasedReference> out;
    const auto manifest_ptr = db.manifest_snapshot();
    const Manifest& manifest = *manifest_ptr;
    if (!manifest.has_aliases()) return out;
    std::vector<std::pair<std::string, std::string>> files;  // document, file
    for (const char* folder : {"scenes", "prefabs"}) {
        std::vector<std::pair<std::string, platform::FileInfo>> found;
        std::string dir, error;
        if (!db.project().inside(folder, dir, error)) continue;
        list_recursive(db.project(), {}, dir, folder, found);
        for (const auto& [rel, fi] : found) {
            if (!rel.ends_with(".json")) continue;
            const std::size_t objects = rel.find("/objects/");
            files.emplace_back(objects != std::string::npos ? rel.substr(0, objects) : std::string(platform::parent_path(rel)), rel);
        }
    }
    for (const AssetRecord& r : db.records()) if (r.kind == Kind::Document) files.emplace_back("assets/" + r.path, "assets/" + r.path);
    for (const auto& [document, file] : files) {
        std::string text;
        core::json::Value v;
        core::json::ParseError perr;
        std::string full, error;
        if (!db.project().inside(file, full, error) || !platform::read_text(full, text) || !core::json::parse(text, v, perr)) continue;
        std::vector<AssetId> ids;
        manifest.collect_aliased(v, ids);
        for (const AssetId id : ids) {
            const ManifestEntry* e = nullptr;
            const SubAssetAlias* a = manifest.find_alias(id, &e);
            if (std::ranges::none_of(out, [&](const AliasedReference& x) { return x.document == document && x.asset == e->path && x.old_name == a->name; }))
                out.push_back(AliasedReference{document, e->path, a->name, a->of});
        }
    }
    return out;
}

std::string stale_reference_text(const StaleReference& r) {
    const std::string asset = r.subasset.empty() ? r.asset : r.asset + " (" + r.subasset + ")";
    return r.file + " names " + r.was.str() + ", a former index id of " + asset + "; the manifest names it " + r.now.str() + ": re-point the reference";
}

std::vector<StaleReference> stale_references(Database& db) {
    std::vector<StaleReference> out;
    const std::vector<ReplacedId> replaced = db.replaced_ids();
    if (replaced.empty()) return out;
    struct Former { const ReplacedId* owner; std::string subasset; };
    std::unordered_map<std::uint64_t, Former> former;
    for (const ReplacedId& x : replaced) {
        former.emplace(x.was.value, Former{&x, {}});
        for (const SubAsset& sub : x.subassets) former.emplace(sub.id.value, Former{&x, sub.name});
    }
    std::vector<std::string> files;
    for (const char* folder : {"scenes", "prefabs"}) {
        std::vector<std::pair<std::string, platform::FileInfo>> found;
        std::string dir, error;
        if (!db.project().inside(folder, dir, error)) continue;
        list_recursive(db.project(), {}, dir, folder, found);
        for (const auto& [rel, fi] : found) if (rel.ends_with(".json")) files.push_back(rel);
    }
    for (const std::string& path : db.paths_of(Kind::Document)) files.push_back("assets/" + path);
    std::vector<AssetId> named;
    const auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    for (const std::string& file : files) {
        std::string text, full, error;
        if (!db.project().inside(file, full, error) || !platform::read_text(full, text)) continue;
        // every run of exactly 16 hex digits is a candidate id
        for (std::size_t i = 0; i < text.size();) {
            if (!hex(text[i])) { ++i; continue; }
            std::size_t end = i;
            while (end < text.size() && hex(text[end])) ++end;
            if (end - i == 16) {
                const AssetId id = AssetId::parse(std::string_view(text).substr(i, 16));
                if (const auto it = former.find(id.value); it != former.end()) {
                    const ReplacedId& x = *it->second.owner;
                    const AssetId now = it->second.subasset.empty() ? x.now : AssetId::sub(x.now, it->second.subasset);
                    if (std::ranges::none_of(out, [&](const StaleReference& s) { return s.file == file && s.was == id; })) out.push_back(StaleReference{file, id, now, x.path, it->second.subasset});
                    if (std::ranges::find(named, x.was) == named.end()) named.push_back(x.was);
                }
            }
            i = end;
        }
    }
    db.keep_replaced(named);
    return out;
}

namespace {
// The packages as one hash: two reads with the same one mount the same files under the same terms.
core::Sha256 packages_hash(std::span<const GamePackage> packages, std::span<const PackageTools> tools, std::string_view refusal) {
    std::string text = refusal.empty() ? std::string() : "refused\n" + std::string(refusal);
    for (const GamePackage& p : packages) {
        text += "- " + p.name + '\n' + p.version + '\n' + p.prefix + '\n' + p.assets + '\n' + p.licence + '\n';
        for (const std::string& o : p.overrides) text += o + '\n';
        for (const auto& [path, f] : p.files) { text += path; text += '\n' + std::to_string(f.size) + ' ' + std::to_string(f.modified_ns) + ' ' + std::to_string(f.changed_ns) + '\n'; }
    }
    for (const PackageTools& t : tools) {
        text += "tools " + t.name + '\n' + t.version + '\n';
        for (const PackageToolFile& f : t.files) text += f.ending + '\n' + f.name + '\n';
    }
    return core::sha256(text);
}
std::int64_t end_after(std::int64_t budget_ns) noexcept { return budget_ns == INT64_MAX ? budget_ns : platform::monotonic_ns() + budget_ns; }
bool over(std::int64_t until) noexcept { return until != INT64_MAX && platform::monotonic_ns() >= until; }
}  // namespace

// The scenes' and prefabs' object files that hold placed copies of `models` from before their roots were rebased, rewritten onto their import.
// A model's `previous` is the importer version of the import before; 0 when this database never imported it, so no copy is known to be from before.
struct Database::RebaseRun {
    struct File { std::string rel, text; std::uint64_t before = 0; std::size_t nodes = 0; std::vector<std::uint32_t> models; };
    std::vector<Rebase> models;
    Published records;  // the documents are looked at too
    std::vector<File> files;  // rewritten here, not on the disk yet
    std::size_t at = 0;
    std::atomic<bool> ended{false};
    jobs::Counter done;

    void look(const platform::ResolvedRoot& project, const std::atomic<bool>& stop) {
        JAGE_PROFILE_ZONE("rebase-placed-copies", "assets");
        std::unordered_map<std::uint64_t, std::uint32_t> owner;
        for (std::uint32_t m = 0; m < models.size(); ++m) for (const std::string& id : models[m].ids) owner.emplace(AssetId::parse(id).value, m);
        std::vector<std::string> paths;
        for (const char* folder : {"scenes", "prefabs"}) {
            std::vector<std::pair<std::string, platform::FileInfo>> found;
            std::string dir, error;
            if (!project.inside(folder, dir, error)) continue;
            list_recursive(project, {}, dir, folder, found);
            for (const auto& [rel, fi] : found) if (rel.ends_with(".json")) paths.push_back(rel);
        }
        for (const auto& doc : records) if (doc->kind == Kind::Document) paths.push_back("assets/" + doc->path);
        records.clear();
        for (const std::string& rel : paths) {
            if (stop.load(std::memory_order_acquire)) return;
            File f;
            std::string full, text, error;
            if (!project.inside(rel, full, error) || !platform::read_text(full, text)) continue;
            // every id the text names: 16 hex digits, anywhere in a longer run too
            for (std::size_t i = 0, run = 0; i < text.size(); ++i) {
                const char c = text[i];
                run = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ? run + 1 : 0;
                if (run < 16) continue;
                const auto named = owner.find(AssetId::parse(std::string_view(text).substr(i - 15, 16)).value);
                if (named != owner.end() && std::ranges::find(f.models, named->second) == f.models.end()) f.models.push_back(named->second);
            }
            core::json::Value v;
            core::json::ParseError perr;
            if (f.models.empty() || !core::json::parse(text, v, perr)) continue;
            std::ranges::sort(f.models);
            for (const std::uint32_t m : f.models) {
                const PlacedRebase moved = rebase_placed_model(v, models[m].roots, models[m].ids);
                if (models[m].previous != 0) for (const std::string& left : moved.left) core::emit(core::Severity::Warning, "assets", models[m].path + ": the placed node " + left + " in " + rel + " holds a transform of neither the import before its rebase nor the current one; left as it is");
                f.nodes += static_cast<std::size_t>(moved.nodes);
            }
            if (f.nodes == 0) continue;
            f.rel = rel;
            f.before = core::file_hash(text);
            f.text = core::json::write(v) + "\n";
            files.push_back(std::move(f));
        }
    }

    // Writes what the look made of the files, each only while it still holds the text the look read; false when its time is over.
    bool write(const platform::ResolvedRoot& project, std::int64_t until) {
        static std::mutex one;  // a file is compared and written by one thread at a time
        while (at < files.size()) {
            File& f = files[at++];
            std::string full, text, error;
            {
                const std::lock_guard lock(one);
                if (project.inside(f.rel, full, error) && platform::read_text(full, text)) {
                    Rebase& first = models[f.models.front()];
                    if (core::file_hash(text) != f.before) {
                        for (const std::uint32_t m : f.models) models[m].stale = true;  // looked at again
                    } else if (!platform::write_text(full, f.text)) {
                        core::emit(core::Severity::Error, "assets", first.path + ": cannot write " + f.rel + " with its placed copy rebased: " + platform::write_failure(full));
                    } else {
                        first.rewrites.push_back({f.rel, f.before, core::file_hash(f.text)});
                        core::emit(core::Severity::Info, "assets", first.path + ": " + std::to_string(f.nodes) + " placed nodes in " + f.rel + " rebased onto the import that bakes the file's axes (model importer version " + std::to_string(kModelImporterVersion) + ")");
                    }
                }
            }
            if (over(until)) return false;
        }
        return true;
    }
};

std::string_view kind_name(Kind k) noexcept {
    switch (k) {
        case Kind::Unknown: return "unknown"; case Kind::Model: return "model"; case Kind::Texture: return "texture"; case Kind::Audio: return "audio";
        case Kind::Font: return "font"; case Kind::Vector: return "vector"; case Kind::Document: return "document"; case Kind::Source: return "source"; case Kind::Other: return "other";
    }
    return "unknown";
}

void register_importer(Importer importer) {
    for (std::string& e : importer.extensions) for (char& c : e) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    registry().push_back(std::move(importer));
}
const Importer* importer_for(std::string_view path) noexcept {
    const std::string ext = lower_ext(path);
    const Importer* found = nullptr;
    std::size_t longest = 0;
    // an ending of two parts (.textureset.json) before its last one; of equal ones the last registration wins
    const auto ends = [&](const std::string& e) {
        return e == ext || (e.size() > ext.size() && path.size() > e.size() && std::ranges::equal(path.substr(path.size() - e.size()), e, [](char a, char b) { return static_cast<char>(a >= 'A' && a <= 'Z' ? a + 32 : a) == b; }));
    };
    for (const Importer& i : registry()) for (const std::string& e : i.extensions) if (e.size() >= longest && ends(e)) { found = &i; longest = e.size(); }
    if (found == nullptr) for (const Importer& i : registry()) if (i.name == "raw") found = &i;
    return found;
}
bool tracked_by_fallback(std::string_view path) noexcept {
    const std::string ext = lower_ext(path);
    for (const Importer& i : registry()) for (const std::string& e : i.extensions) if (e == ext) return false;
    return importer_for(path) != nullptr;
}
std::span<const std::string_view> default_ignored_names() noexcept { return kDefaultIgnored; }
bool ignore_matches(std::string_view pattern, std::string_view relative) noexcept {
    const std::size_t slash = relative.find_last_of('/');
    const std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);
    return glob(pattern, pattern.find('/') != std::string_view::npos ? relative : name);
}
std::span<const Importer> importers() noexcept { return registry(); }

namespace {
std::atomic<std::uint64_t> g_stage_seq{0};
struct StageDir {
    std::string path;
    ~StageDir() { if (!path.empty()) (void)platform::remove_directory(path); }
};
std::string make_stage_dir(const std::string& cache_dir) {
    const std::uint64_t seq = g_stage_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    return platform::join(platform::join(platform::join(cache_dir, "intermediate"), ".staging"),
                          std::to_string(platform::current_process_id()) + "-" + std::to_string(seq));
}
void sweep_dead_staging_dirs(const std::string& cache_dir) {
    const std::string staging = platform::join(platform::join(cache_dir, "intermediate"), ".staging");
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(staging, entries)) return;
    const std::uint32_t self_pid = platform::current_process_id();
    for (const platform::FileInfo& e : entries) {
        if (!e.directory || e.link) continue;
        const std::size_t dash = e.name.find('-');
        if (dash == std::string::npos || dash == 0) continue;
        std::uint64_t pid = 0;
        bool digits = true;
        for (std::size_t i = 0; i < dash; ++i) {
            if (e.name[i] < '0' || e.name[i] > '9') { digits = false; break; }
            pid = pid * 10 + static_cast<std::uint64_t>(e.name[i] - '0');
            if (pid > 0xFFFFFFFFu) { digits = false; break; }
        }
        if (!digits || pid == 0 || pid == self_pid) continue;
        if (!platform::process_alive(static_cast<std::uint32_t>(pid))) (void)platform::remove_directory(platform::join(staging, e.name));
    }
}
std::string intermediate_dir_of(const std::string& cache_dir, const std::string& hex) {
    return platform::join(platform::join(platform::join(cache_dir, "intermediate"), hex.substr(0, 2)), hex);
}
bool install_staged_files(const std::string& stage_dir, const std::string& actual_dir, std::span<const std::string> files, std::string& error) {
    if (!platform::create_directories(actual_dir)) { error = "cannot create intermediate directory: " + platform::write_failure(actual_dir); return false; }
    for (const std::string& name : files) {
        std::string folded;
        if (!safe_relative(name, folded)) { error = "invalid intermediate file name: " + name; return false; }
        const std::string src = platform::join(stage_dir, folded);
        const std::string dst = platform::join(actual_dir, folded);
        if (!platform::create_directories(std::string(platform::parent_path(dst))) || !platform::replace_file(src, dst)) {
            error = "cannot install intermediate file: " + folded;
            return false;
        }
    }
    return true;
}
}  // namespace

struct Database::Pending {
    AssetId id;
    std::string relative;
    std::string record;                       // the path its record has by now, under the records' lock; empty once that record went
    std::vector<std::uint8_t> bytes;
    core::json::Value settings;
    ImportInput input;
    ImportOutput output;
    const Importer* importer = nullptr;
    const DerivationCache* cache = nullptr;  // the server holds packed intermediates
    core::Sha256 base_key;                    // source, importer, version and settings
    std::vector<std::string> known_deps;      // what the previous import of this asset read
    std::vector<std::string> known_folded;
    DependencySnapshot pre;
    std::string queued_dir;                   // immutable dir named at queue time for superseding checks
    std::string actual_dir;                   // verified dir installed after import or restore
    std::vector<std::string> resolved_deps;
    std::vector<std::string> retry_deps;
    std::uint8_t attempt = 0;
    bool needs_reimport = false;
    DependencySnapshot met;                   // what the import read of them, for the one that runs again
    bool reads = false;                       // the job reads the source: the pass had no bytes of it
    std::uint64_t held = 0;                   // of queued_bytes_
    std::optional<core::Sha256> moved;        // what it hashed to where that is not what the pass recorded
    std::uint32_t previous_version = 0;       // the importer version of the previous import
    std::string licence;                      // it was queued under, for the one that runs again
    std::shared_ptr<const platform::ResolvedRoot> project;
    std::shared_ptr<jobs::Counter> done = std::make_shared<jobs::Counter>();
    std::atomic<bool> finished{false};
    std::atomic<bool> restored{false};
};

struct Database::InFlight {
    bool from_poll = false;
    std::thread::id owner{};
    std::shared_ptr<jobs::Counter> counter;
    std::string intermediate_dir;
};

Database::Database(std::string_view project_root) : root_(platform::normalize(project_root)), resolved_(std::make_shared<const platform::ResolvedRoot>(root_)) { set_writes_ = std::make_shared<SetWrites>(); }
Database::Database(std::shared_ptr<const platform::ResolvedRoot> project_root)
    : root_(project_root != nullptr ? platform::normalize(project_root->as_given()) : std::string()),
      resolved_(project_root != nullptr ? std::move(project_root) : std::make_shared<const platform::ResolvedRoot>(std::string())) { set_writes_ = std::make_shared<SetWrites>(); }
Database::~Database() {
    {
        std::unique_lock lock(reads_->mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            const core::LoadWait held("closing the database of an active asset read", root_);
            lock.lock();
        }
        reads_->closed = true;  // queued jobs give up their read without touching the database
        for (auto& [id, flight] : checking_) {
            flight->readers.clear();
            flight->finish("the project was closed");
        }
    }
    parts_watch_.reset();
    while (true) {
        std::vector<std::shared_ptr<jobs::Counter>> waits;
        {
            const std::unique_lock poll_lock(poll_mutex_);
            const std::unique_lock lock(records_mutex_);
            if (pending_.empty() && rebase_run_ == nullptr) break;
            for (auto& p : pending_) waits.push_back(p->done);
            if (rebase_run_ != nullptr) waits.push_back(std::shared_ptr<jobs::Counter>(rebase_run_, &rebase_run_->done));
        }
        for (const auto& c : waits) if (!c->done()) {
            const core::LoadWait held("a scan finishing imports");
            jobs::wait(*c);
        }
        {
            const std::unique_lock poll_lock(poll_mutex_);
            const std::unique_lock lock(records_mutex_);
            if (rebase_run_ != nullptr && !dropping_.load(std::memory_order_acquire) && rebase_run_->write(project(), kNoEnd)) end_rebase_locked(*rebase_run_);
            rebase_run_.reset();
            if (dropping_.load(std::memory_order_acquire)) pending_.clear();
            else (void)apply_finished();
        }
    }
    if (probed_.load(std::memory_order_acquire)) {
        const std::string probe = volume_clock_file(cache_dir());
        if (platform::exists(probe)) (void)platform::remove_file(probe);
    }
    core::mutex_end(packages_mutex_, poll_mutex_, inflight_mutex_, index_write_mutex_, manifest_write_mutex_, missing_mutex_, verified_mutex_, probe_mutex_);
}

namespace {
void add_files_of(std::span<const GamePackage> packages, const std::vector<std::string>& ignore, std::vector<std::pair<std::string, platform::FileInfo>>& files) {
    for (const GamePackage& p : packages) for (const auto& [relative, info] : p.files) {
        if (relative.starts_with('.') || relative.find("/.") != std::string::npos) continue;
        const std::string path = p.prefix + "/" + relative;
        if (!ignored(&ignore, path)) files.emplace_back(path, info);
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    files.erase(std::unique(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), files.end());
}
}  // namespace

void Database::add_package_files(std::vector<std::pair<std::string, platform::FileInfo>>& files, const std::vector<std::string>& ignore) const { add_files_of(packages_, ignore, files); }

std::string Database::package_refusal() const {
    for (const Issue& i : issues_)
        if (!i.id.valid() && i.path == "project.json packages") return i.reason;
    return {};
}

bool Database::mount_packages() {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    skip_packages_ = false;
    if (package_mounts_ == nullptr && platform::read_only_root(root_).empty()) package_mounts_ = PackageMounts::open(root_);
    return refresh_packages();
}

bool Database::refresh_packages() {
    if (package_mounts_ == nullptr) return true;
    std::string error;
    std::vector<GamePackage> packages;
    std::vector<PackageTools> tools;
    std::erase_if(issues_, [](const Issue& i) { return !i.id.valid() && i.path == "project.json packages"; });
    if (!package_mounts_->refresh(packages, error, &tools)) {
        packages_seen_ = packages_hash({}, {}, error);
        issues_.push_back(Issue{{}, "project.json packages", error});
        core::emit(core::Severity::Error, "assets", error);
        return false;
    }
    const bool had_packages = !packages_.empty();
    packages_seen_ = packages_hash(packages, tools, {});
    if (tools != *tools_) {
        tools_ = std::make_shared<const std::vector<PackageTools>>(std::move(tools));
        revision_.fetch_add(1, std::memory_order_acq_rel);
    }
    { const std::lock_guard lock(packages_mutex_); packages_ = std::move(packages); }
    if (!had_packages && packages_.empty() && std::ranges::none_of(manifest_.entries(), [](const ManifestEntry& e) { return e.settings.find("_package") != nullptr; })) return true;
    std::vector<AssetId> gone;
    for (const ManifestEntry& e : manifest_.entries()) {
        const GamePackage* p = package_for(packages_, e.path);
        if (e.settings.find("_package") != nullptr && (p == nullptr || p->name != e.provenance.entry)) gone.push_back(e.id);
    }
    for (const AssetId id : gone) {
        events_.push_back(ChangeEvent{ChangeEvent::Removed, id, std::as_const(manifest_).find(id)->path});
        for (std::size_t at = record_of_locked(id); at != SharedIndex::npos; at = record_of_locked(id)) drop_record_locked(at);
    }
    (void)manifest_.remove(gone);
    const auto ignore = ignore_patterns();
    bool changed = !gone.empty();
    std::unordered_map<std::string, AssetId> paths;
    std::unordered_set<std::uint64_t> aliases;
    for (const ManifestEntry& entry : manifest_.entries()) {
        paths.emplace(entry.path, entry.id);
        for (const auto& alias : entry.aliases) aliases.insert(alias.id.value);
    }
    for (const GamePackage& p : packages_) {
        for (const auto& [relative, info] : p.files) {
            if (relative.starts_with('.') || relative.find("/.") != std::string::npos) continue;
            const std::string path = p.prefix + "/" + relative;
            if (ignored(&ignore, path)) continue;
            (void)info;
            if (is_settings_file(path)) continue;
            const AssetId package_id = AssetId::sub(AssetId{0x6a6167657061636bULL}, p.name + "/" + relative);
            const auto existing = paths.find(path);
            const ManifestEntry* found = existing == paths.end() ? nullptr : std::as_const(manifest_).find(existing->second);
            const AssetId id = found == nullptr ? package_id : found->id;
            if (found != nullptr && id != package_id && std::ranges::none_of(found->aliases, [package_id](const SubAssetAlias& a) { return a.id == package_id; })) {
                if (std::as_const(manifest_).find(package_id) != nullptr || aliases.contains(package_id.value)) { core::emit(core::Severity::Error, "assets", "package asset id collision: " + path); return false; }
                manifest_.find(id)->aliases.push_back({path, package_id, {}});
                aliases.insert(package_id.value);
                core::emit(core::Severity::Warning, "assets", "package adoption keeps " + id.str() + " at " + path + "; package id " + package_id.str() + " is an alias");
                changed = true;
            }
            if (found == nullptr) {
                if (std::as_const(manifest_).find(id) != nullptr) { core::emit(core::Severity::Error, "assets", "package asset id collision: " + path); return false; }
                ManifestEntry entry;
                entry.id = id; entry.path = path;
                (void)manifest_.add(std::move(entry));
                paths.emplace(path, id);
                changed = true;
            }
            const ManifestEntry* listed = std::as_const(manifest_).find(id);
            const core::json::Value* mark = listed->settings.find("_package");
            const auto same = [&](std::string_view key, std::string_view value) {
                const auto* field = mark == nullptr ? nullptr : mark->find(key);
                return field != nullptr && field->as_string() == value;
            };
            if (!same("name", p.name) || !same("version", p.version) || listed->licence != p.licence) {
                ManifestEntry* entry = manifest_.find(id);
                if (entry->settings.is_null()) entry->settings = core::json::Value(core::json::Object{});
                entry->settings.set("_package", core::json::Value(core::json::Object{{"name", core::json::Value(p.name)}, {"version", core::json::Value(p.version)}}));
                entry->licence = p.licence;
                entry->provenance = {"package", p.name, p.version};
                ++settings_asked_;
                changed = true;
            }
        }
    }
    if (changed) { publish_manifest_locked(); revision_.fetch_add(1, std::memory_order_acq_rel); }
    return true;
}

namespace detail {
namespace {
std::mutex g_open_parts_mutex;
std::pair<void (*)(void*), void*> g_open_parts_pause{nullptr, nullptr};
}  // namespace
void set_open_parts_pause(void (*fn)(void*), void* user) {
    const std::lock_guard lock(g_open_parts_mutex);
    g_open_parts_pause = {fn, user};
}
}  // namespace detail

namespace {
std::pair<void (*)(void*), void*> open_parts_pause() {
    const std::lock_guard lock(detail::g_open_parts_mutex);
    return detail::g_open_parts_pause;
}
// a path as the folded index compares it: ASCII case folded where the file system folds it
std::string folded_path(std::string_view s) {
    std::string out(s);
#if defined(_WIN32) || defined(__APPLE__)
    for (char& c : out) c = fold(c);
#endif
    return out;
}
// an import that ran with something missing (a model's texture): one issue per warning its metadata keeps
void push_warnings(std::vector<Issue>& issues, const AssetRecord& r) {
    if (const core::json::Value* w = r.metadata.find("warnings"); w != nullptr && w->type() == core::json::Type::Array)
        for (const core::json::Value& x : w->as_array()) if (x.type() == core::json::Type::String) issues.push_back(Issue{r.id, r.path, x.as_string()});
}
void push_tool_issues(std::vector<Issue>& issues, const AssetRecord& r) {
    for (const ToolIssues& t : r.tool_issues)
        for (const std::string& reason : t.reasons) issues.push_back(Issue{r.id, r.path, t.tool + ": " + reason});
}
// the sub-assets of `id` by name; a name an import gives twice (two materials of one name) is one sub-asset
std::vector<SubAsset> subassets_named(AssetId id, std::span<const std::string> names) {
    std::vector<SubAsset> out;
    for (const std::string& name : names) if (std::ranges::none_of(out, [&](const SubAsset& s) { return s.name == name; })) out.push_back(SubAsset{name, AssetId::sub(id, name)});
    return out;
}
}  // namespace

std::string Database::assets_dir() const { return platform::join(root_, "assets"); }
std::string Database::cache_dir() const { return platform::join(root_, "cache"); }
bool Database::manifest_writable() const {
    std::string full, error;
    if (manifest_file(*resolved_, full, error)) return true;
    core::emit(core::Severity::Error, "assets", error);
    return false;
}
std::string Database::checked_file(std::string_view relative) const {
    std::string full, error;
    return file(relative, full, error) ? full : std::string();
}
bool Database::file(std::string_view relative, std::string& full, std::string& error, platform::PathRefusal* why) const {
    return project_file(*resolved_, relative, full, error, why);
}

bool Database::package_asset(std::string_view path) const {
    const std::lock_guard lock(packages_mutex_);
    return package_for(packages_, path) != nullptr;
}

std::shared_ptr<const Manifest> Database::manifest_snapshot() const {
    const std::shared_lock lock(records_mutex_);
    return published_manifest_;
}

bool Database::set_entry_settings(AssetId id, core::json::Value settings) {
    const std::unique_lock lock(records_mutex_);
    ManifestEntry* e = manifest_.find(id);
    if (e == nullptr || e->settings.find("_package") != nullptr) return false;
    e->settings = std::move(settings);
    manifest_.touch(id);
    publish_manifest_locked();
    return true;
}

bool Database::set_entry_import(AssetId id, core::json::Value settings, std::vector<SubAssetAlias> aliases) {
    const std::unique_lock lock(records_mutex_);
    ManifestEntry* e = manifest_.find(id);
    if (e == nullptr || e->settings.find("_package") != nullptr) return false;
    e->settings = std::move(settings);
    e->aliases = std::move(aliases);  // no touch: the save tells by the snapshot that a field went, and takes it off the file
    publish_manifest_locked();
    return true;
}

bool Database::rename_subasset(AssetId id, core::json::Value settings, std::string_view from, std::string_view to) {
    const std::unique_lock lock(records_mutex_);
    ManifestEntry* e = manifest_.find(id);
    if (e == nullptr || e->settings.find("_package") != nullptr || from == to) return false;
    // an alias of `to` that reaches another sub-asset carries references to that one
    if (std::ranges::any_of(e->aliases, [&](const SubAssetAlias& a) { return a.name == to && a.of != from; })) return false;
    e->settings = std::move(settings);
    std::erase_if(e->aliases, [&](const SubAssetAlias& a) { return a.name == to; });
    for (SubAssetAlias& a : e->aliases) if (a.of == from) a.of = std::string(to);
    if (std::ranges::none_of(e->aliases, [&](const SubAssetAlias& a) { return a.name == from; })) e->aliases.push_back(SubAssetAlias{std::string(from), AssetId::sub(id, from), std::string(to)});
    manifest_.touch(id);
    publish_manifest_locked();
    return true;
}

bool Database::set_entry_missing(AssetId id, bool missing) {
    const std::unique_lock lock(records_mutex_);
    ManifestEntry* e = manifest_.find(id);
    if (e == nullptr) return false;
    e->missing = missing;
    manifest_.touch(id);
    publish_manifest_locked();
    return true;
}

AssetId Database::resolve_id(AssetId id) const noexcept {
    const std::shared_lock lock(records_mutex_);
    return manifest_.resolve(id);
}

bool Database::open() {
    JAGE_PROFILE_ZONE("open", "assets");
    const std::unique_lock gate(reads_->mutex, std::try_to_lock);
    if (!gate.owns_lock() || !idle()) return false;
    forget_model_texture_warnings(*this);
    stood_.clear();
    checking_.clear();
    incomplete_reported_.clear();
    imports_repaired_ = 0;
    if (!platform::is_directory(root_) && !platform::create_directories(root_)) return false;
    CacheServerClient server = cache_server_for_project(root_);
    if (!server.url.empty()) server.token = cache_token_from_environment();
    register_basic_importers();
    const std::uint64_t max_bytes = derivation_cache_max_bytes_for_project(root_);
    derivations_ = std::make_unique<DerivationCache>(platform::join(cache_dir(), "derived"), std::move(server), max_bytes, only_reads_);
    if (!derivations_->read_only()) sweep_dead_staging_dirs(cache_dir());
    const platform::detail::MountHit mount = platform::detail::mounted(root_);
    if (!mount) return read_lists();
    if (!open_mounted(mount.tree)) return false;
    if (const auto pause = open_parts_pause(); pause.first != nullptr) pause.first(pause.second);
    parts_watch_ = platform::watch_mount(root_, [this] { refresh_parts(); });
    // a growth since the lists were read, by this database or the one it shares them with, is read here
    refresh_parts();
    return true;
}

void Database::begin_use(std::string_view kind) {
    if (derivations_ != nullptr && !derivations_->read_only()) use_ = std::make_unique<DerivationCache::UseSession>(*derivations_, kind);
}

// What open() made of a mounted build's lists; its blocks are shared, not copied.
struct Database::Opened {
    Manifest manifest;
    Published published;
    SharedIndex by_path, by_folded, by_id, by_part;
    std::vector<Issue> issues;
    std::unordered_set<std::uint64_t> issue_ids;
    std::vector<ChangeEvent> events;
    std::vector<ReplacedId> replaced;
    std::unordered_map<std::uint64_t, Due> due;
    std::deque<AssetId> due_order;
    std::vector<std::string> parts_taken;
    std::unordered_set<std::string> part_paths;
    std::size_t subassets_restored = 0;
    bool save_due = false, reconcile_due = false, indexed = false, listed = false;
};

bool Database::open_mounted(const std::shared_ptr<const platform::MountedTree>& tree) {
    struct Kept {
        std::mutex mutex;  // held over the read: a second database waits for the first one's lists
        std::string root;
        std::weak_ptr<const platform::MountedTree> tree;
        std::weak_ptr<const Opened> opened;
    };
    static auto* const kept = new Kept();
    {
        const std::lock_guard one(kept->mutex);
        opened_ = kept->root == root_ && kept->tree.lock() == tree ? kept->opened.lock() : nullptr;
        if (opened_ == nullptr) {
            if (!read_lists()) return false;
            // the manifest of a build names every asset it ships
            const bool listed = indexed_.load(std::memory_order_relaxed) && listing_.load(std::memory_order_acquire) != Listing::Refuse;
            listed_.store(listed, std::memory_order_release);
            opened_ = std::make_shared<const Opened>(Opened{manifest_, published_, path_index_, folded_index_, id_index_, part_index_, issues_, issue_ids_, events_, replaced_, due_, due_order_, parts_taken_, part_paths_,
                                                            subassets_restored_, poll_save_due_, reconcile_due_, indexed_.load(std::memory_order_relaxed), listed});
            kept->root = root_;
            kept->tree = tree;
            kept->opened = opened_;
            detail::keep_list(opened_);
            return true;
        }
    }
    JAGE_PROFILE_ZONE("open.shared", "assets");
    const Opened& o = *opened_;
    manifest_ = o.manifest;
    published_ = o.published;
    path_index_ = o.by_path;
    folded_index_ = o.by_folded;
    id_index_ = o.by_id;
    part_index_ = o.by_part;
    records_.clear();
    for (const std::shared_ptr<const AssetRecord>& r : published_) records_.push_back(*r);
    issues_ = o.issues;
    issue_ids_ = o.issue_ids;
    events_ = o.events;
    replaced_ = o.replaced;
    due_ = o.due;
    due_order_ = o.due_order;
    parts_taken_ = o.parts_taken;
    part_paths_ = o.part_paths;
    subassets_restored_ = o.subassets_restored;
    poll_save_due_ = o.save_due;
    reconcile_due_ = o.reconcile_due;
    touched_records_.clear();
    records_moved_ = manifest_touched_ = false;
    ++index_generation_;
    publish_manifest_locked();
    listed_.store(o.listed && listing_.load(std::memory_order_acquire) != Listing::Refuse, std::memory_order_release);
    indexed_.store(o.indexed, std::memory_order_release);
    return true;
}

bool Database::read_lists() {
    std::string manifest_path, manifest_error;
    // a database without a project folder starts with an empty manifest and reads no file
    if (!root_.empty() && !manifest_file(project(), manifest_path, manifest_error)) {
        core::emit(core::Severity::Error, "assets", manifest_error);
        return false;
    }
    if (!manifest_.load(manifest_path)) return false;
    const bool had_package_entries = std::ranges::any_of(manifest_.entries(), [](const ManifestEntry& e) { return e.settings.find("_package") != nullptr; });
    if (!skip_packages_ && platform::read_only_root(root_).empty()) {
        package_mounts_ = PackageMounts::open(root_);
        if (!refresh_packages()) return false;
    }
    // the probe files of processes that ended (manual 10, "Watched folder")
    std::vector<platform::FileInfo> cached;
    if (!only_reads_ && platform::list_directory(cache_dir(), cached)) {
        for (const platform::FileInfo& f : cached) {
            if (f.directory || !f.name.starts_with("volume-clock.")) continue;
            const std::string_view digits = std::string_view(f.name).substr(13);
            std::uint32_t pid = 0;
            const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), pid);
            if (res.ec != std::errc{} || res.ptr != digits.data() + digits.size() || pid == platform::current_process_id() || platform::process_alive(pid)) continue;
            (void)platform::remove_file(platform::join(cache_dir(), f.name));
        }
    }
    parts_taken_.clear();
    part_paths_.clear();
    parts_watch_.reset();
    records_.clear();  // a second open reads the index anew
    replaced_.clear();
    IntermediateFolders folders(platform::join(cache_dir(), "intermediate"));
    bool loaded = load_index(platform::join(cache_dir(), "index.json"), folders);
    if (take_parts_locked(false, folders)) loaded = true;
    if (!packages_.empty() || had_package_entries) {
        std::unordered_map<std::string, const ManifestEntry*> paths;
        for (const ManifestEntry& entry : manifest_.entries()) paths.emplace(entry.path, &entry);
        std::erase_if(records_, [&](const AssetRecord& r) {
            const auto at = paths.find(r.path);
            if (package_for(packages_, r.path) != nullptr && at != paths.end() && at->second->id != r.id) return true;
            core::json::Value settings;
            core::json::ParseError error;
            const ManifestEntry* entry = std::as_const(manifest_).find(r.id);
            return (entry == nullptr || entry->path != r.path) && core::json::parse(r.import_settings, settings, error) && settings.find("_package") != nullptr;
        });
        for (AssetRecord& r : records_) if (package_for(packages_, r.path) != nullptr && !imported_under_settings(r, std::as_const(manifest_).find(r.id))) r.imported = false;
    }
    for (const AssetRecord& r : records_) note_issues_locked(r, r.imported);
    publish_all_locked();
    reconcile_records_locked();
    publish_touched_locked();
    indexed_.store(loaded, std::memory_order_release);
    return true;
}

std::string Database::index_part_clash_locked(const core::json::Value& root) const {
    std::unordered_set<std::uint64_t> ids;
    std::unordered_set<std::string> paths;
    for (const AssetRecord& r : records_) { ids.insert(r.id.value); paths.insert(folded_path(r.path)); }
    const core::json::Value* arr = root.find("records");
    if (arr == nullptr || arr->type() != core::json::Type::Array) return {};
    for (const core::json::Value& v : arr->as_array()) {
        const auto* id = v.find("id");
        const auto* path = v.find("path");
        if (id == nullptr || path == nullptr) continue;
        if (!ids.insert(AssetId::parse(id->as_string()).value).second) return "holds a record of id " + id->as_string() + " a second time";
        if (!paths.insert(folded_path(path->as_string())).second) return "holds a record of assets/" + path->as_string() + " a second time";
    }
    return {};
}

bool Database::take_parts_locked(bool announce, IntermediateFolders& folders) {
    bool any = false;
    for (const std::string& pack : platform::sealed_parts(root_)) {
        if (std::ranges::find(parts_taken_, pack) != parts_taken_.end()) continue;
        parts_taken_.push_back(pack);
        any = true;
        const std::string dir = platform::join(platform::join(root_, "sealed"), pack);
        const std::string manifest_part = platform::join(dir, "assets.manifest.json");
        const std::string index_part = platform::join(dir, "cache/index.json");
        core::json::Value index;
        std::string text, error, refused = "sealed/" + pack + "/assets.manifest.json";
        if (core::json::ParseError pe; platform::read_text(index_part, text) && core::json::parse(text, index, pe)) {
            if (std::string clash = index_part_clash_locked(index); !clash.empty()) { refused = "sealed/" + pack + "/cache/index.json"; error = index_part + " " + clash; }
        } else {
            index = core::json::Value();
        }
        if (error.empty() && platform::exists(manifest_part)) (void)manifest_.add_part(manifest_part, error);
        if (!error.empty()) {
            issues_.push_back(Issue{{}, refused, error});
            core::emit(core::Severity::Error, "assets", error + ": the assets of pack " + pack + " stay unknown");
            continue;
        }
        const std::size_t before = records_.size();
        if (index.type() == core::json::Type::Object && load_index_value(index)) folders.check(records_, before);
        for (std::size_t i = before; i < records_.size(); ++i) {
            part_paths_.insert(records_[i].path);
            if (!announce) continue;
            note_issues_locked(records_[i], records_[i].imported);
            events_.push_back(ChangeEvent{ChangeEvent::Added, records_[i].id, records_[i].path});
        }
    }
    // the order of the records is the same whichever pack opened first
    if (any) std::ranges::stable_sort(records_, [&](const AssetRecord& a, const AssetRecord& b) {
        const bool pa = part_paths_.contains(a.path), pb = part_paths_.contains(b.path);
        return pa != pb ? pb : pa && a.path < b.path;
    });
    return any;
}

void Database::refresh_parts() {
    JAGE_PROFILE_ZONE("refresh_parts", "assets");
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    IntermediateFolders folders(platform::join(cache_dir(), "intermediate"));
    if (!take_parts_locked(true, folders)) return;
    publish_all_locked();
    reconcile_records_locked();
    publish_touched_locked();
    indexed_.store(true, std::memory_order_release);
    revision_.fetch_add(1, std::memory_order_acq_rel);
}

void Database::adopt_entry_locked(std::size_t at, const ManifestEntry& given) {
    const ManifestEntry e = given;
    const AssetId was = records_[at].id;
    // an id another source keeps is no stale one: what names it reaches that source from now on
    const ManifestEntry* keeps = std::as_const(manifest_).find(was);
    // a chain of renames names the newest id; an id the manifest takes back is no longer stale
    for (ReplacedId& x : replaced_) if (x.now == was && (keeps == nullptr || x.path == records_[at].path)) x.now = e.id;
    std::erase_if(replaced_, [&](const ReplacedId& x) { return x.was == e.id; });
    if (keeps == nullptr && std::ranges::none_of(replaced_, [&](const ReplacedId& x) { return x.was == was; })) replaced_.push_back(ReplacedId{was, e.id, records_[at].path, records_[at].subassets});
    if (issue_ids_.contains(was.value) || issue_ids_.contains(e.id.value)) std::erase_if(issues_, [&](const Issue& i) { return (i.id == was || i.id == e.id) && i.path == records_[at].path; });
    if (checked_.contains(was.value)) { note_checked_locked(was, false); note_checked_locked(e.id, true); }
    name_record_locked(at, e.id);
    AssetRecord& r = edit_record_locked(at);
    if (!e.subassets.empty()) r.subassets = e.subassets;
    else for (SubAsset& sub : r.subassets) sub.id = AssetId::sub(e.id, sub.name);
    // settings the import did not run under: the record is a placeholder until it imports under the entry's
    if (!imported_under_settings(r, &e)) { r.imported = false; ask_import_locked(r.id, false, nullptr); }
    note_issues_locked(r, r.imported);
    events_.push_back(keeps != nullptr ? ChangeEvent{ChangeEvent::Modified, was, keeps->path} : ChangeEvent{ChangeEvent::Removed, was, r.path});
    events_.push_back(ChangeEvent{ChangeEvent::Added, r.id, r.path});
}

bool Database::take_stray_locked(std::size_t at, const std::string* other, Standing* standing, std::size_t& adopted, std::size_t& dropped) {
    const AssetRecord& r = records_[at];
    const ManifestEntry* own = std::as_const(manifest_).find(r.id);
    if (own != nullptr && own->path == r.path) return true;
    const ManifestEntry* named = std::as_const(manifest_).find_path(r.path);
    if (named != nullptr && named->id == r.id) return true;  // two sources of one id: each record stays its own source's
    if (r.in_flight) return false;
    if (named != nullptr) { adopt_entry_locked(at, *named); ++adopted; return true; }
    // the id is another present source's entry while this source is present too: it is listed anew, as a scan without the index lists it
    if (own == nullptr) return true;
    if (other != nullptr && *other != own->path) return false;  // the entries moved on since the walk
    if (standing != nullptr && (!standing->apart(own->path, r.path) || !standing->holds(r.path))) return true;
    if (issue_ids_.contains(r.id.value)) std::erase_if(issues_, [&](const Issue& x) { return x.id == r.id && x.path == r.path; });
    drop_record_locked(at);
    ++dropped;
    return true;
}

void Database::reconcile_records_locked() {
    reconcile_due_ = false;
    std::size_t adopted = 0, dropped = 0;
    Standing standing(project());
    for (std::size_t i = records_.size(); i-- > 0;) if (!take_stray_locked(i, nullptr, &standing, adopted, dropped)) reconcile_due_ = true;
    if (adopted + dropped > 0)
        core::emit(core::Severity::Info, "assets", "index: " + std::to_string(adopted) + " records took the id their manifest entry names, " + std::to_string(dropped) + " gave up another source's id");
}

std::vector<ReplacedId> Database::replaced_ids() const {
    const std::shared_lock lock(records_mutex_);
    return replaced_;
}

void Database::keep_replaced(std::span<const AssetId> named) {
    const std::unique_lock lock(records_mutex_);
    std::erase_if(replaced_, [&](const ReplacedId& x) { return std::ranges::find(named, x.was) == named.end(); });
}

namespace {
// the text of the nearest file `name` in the folder of `relative` or above it, below assets/
bool nearest_file(const platform::ResolvedRoot& root, std::string_view relative, std::string_view name, std::string& text, std::string& folder) {
    folder = std::string(platform::parent_path(relative));
    while (true) {
        std::string full, error;
        if (project_file(root, folder.empty() ? std::string(name) : folder + "/" + std::string(name), full, error) && platform::read_text(full, text)) return true;
        if (folder.empty()) return false;
        folder = std::string(platform::parent_path(folder));
    }
}
std::string folder_licence(const platform::ResolvedRoot& root, std::string_view relative, std::string_view fallback) {
    std::string text, folder;
    if (!nearest_file(root, relative, ".licence", text, folder)) return std::string(fallback);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    return text;
}
core::json::Value project_new_pictures(const platform::ResolvedRoot& root) {
    std::string full, text, outside, error;
    core::json::Value project;
    core::json::ParseError unread;
    if (!root.inside("project.json", full, outside) || !platform::read_text(full, text) || !core::json::parse(text, project, unread)) return {};
    const core::json::Value* settings = project.find("settings");
    core::json::Value out = settings != nullptr ? new_picture_settings(*settings, error) : core::json::Value();
    if (!error.empty()) core::emit(core::Severity::Warning, "assets", "project.json: " + error + "; new pictures come in as ordinary textures");
    return out;
}
Provenance folder_provenance(const platform::ResolvedRoot& root, std::string_view relative) {
    std::string text, folder;
    core::json::Value v;
    core::json::ParseError err;
    Provenance p;
    if (!nearest_file(root, relative, ".provenance.json", text, folder) || !core::json::parse(text, v, err)) return p;
    if (const auto* x = v.find("library")) p.library = x->as_string();
    if (const auto* x = v.find("entry")) p.entry = x->as_string();
    if (const auto* x = v.find("revision")) p.revision = x->as_string();
    if (p.library != "package") return p;
    core::emit(core::Severity::Error, "assets", ".provenance.json library name package is reserved for declared packages: " + folder);
    return {};
}
}  // namespace

std::string Database::licence_for_with_default(std::string_view relative, std::string_view fallback) const {
    {
        const std::lock_guard lock(packages_mutex_);
        if (const GamePackage* p = package_for(packages_, relative)) return p->licence;
    }
    return folder_licence(*resolved_, relative, fallback);
}

std::string Database::licence_for(std::string_view relative) const {
    std::string fallback;
    {
        const std::shared_lock lock(records_mutex_);
        fallback = std::string(manifest_.default_licence());
    }
    return licence_for_with_default(relative, fallback);
}

Provenance Database::provenance_for(std::string_view relative) const {
    {
        const std::lock_guard lock(packages_mutex_);
        if (const GamePackage* p = package_for(packages_, relative)) return {"package", p->name, p->version};
    }
    return folder_provenance(*resolved_, relative);
}

bool Database::load_index(std::string_view file, IntermediateFolders& folders) {
    std::string text;
    if (!platform::read_text(file, text)) return false;
    detail::count_list_read();
    core::json::Value root;
    core::json::ParseError err;
    platform::ThreadHandle listing;
    // On large loose indexes the listings run beside the parse, even before the job pool starts.
    if (text.size() >= 512 * 1024 && platform::read_only_root(root_).empty() && !core::on_frame_thread()) {
        (void)platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, [](void* data) {
            const jobs::BackgroundScope background;
            static_cast<IntermediateFolders*>(data)->list();
        }, &folders, listing);
    }
    const bool loaded = core::json::parse(text, root, err) && load_index_value(root);
    JAGE_PROFILE_ZONE("open.intermediate", "assets");
    if (listing.joinable) {
        const core::LoadWait held("checking the intermediate folders", root_);
        platform::join_thread(listing);
    }
    if (loaded) folders.check(records_, 0);
    return loaded;
}

bool Database::load_index_value(const core::json::Value& root) {
    const core::json::Value* arr = root.find("records");
    if (arr == nullptr) return false;
    for (const core::json::Value& v : arr->as_array()) {
        AssetRecord r;
        const auto* id = v.find("id");
        const auto* path = v.find("path");
        if (id == nullptr || path == nullptr) continue;
        r.id = AssetId::parse(id->as_string());
        r.path = path->as_string();
        // the content hash, 64 hex digits via from_chars: a corrupt index is an error return, never std::stoul's exception
        bool hash_ok = true;
        if (const auto* x = v.find("hash")) {
            const std::string& h = x->as_string();
            core::Sha256 parsed{};
            hash_ok = h.size() == 64;
            for (std::size_t i = 0; hash_ok && i < 32; ++i) {
                const char* first = h.data() + i * 2;
                const auto res = std::from_chars(first, first + 2, parsed.bytes[i], 16);
                hash_ok = res.ec == std::errc{} && res.ptr == first + 2;
            }
            if (hash_ok) r.content_hash = parsed;
        }
        if (const auto* x = v.find("size")) r.size = static_cast<std::uint64_t>(x->as_int());
        if (const auto* x = v.find("modified")) r.modified_ns = x->as_int();
        if (const auto* x = v.find("changed"); x != nullptr && x->type() == core::json::Type::Int) r.changed_ns = x->as_int();
        if (!hash_ok) r.modified_ns = -1;  // a malformed hash: the stamp no longer matches, so the next scan hashes the file again and re-imports it
        // version 2: an index without the mark (version 1, an older binary's) vouches for no stamp
        if (const auto* x = v.find("settled"); x != nullptr && x->type() == core::json::Type::Bool) r.stamp_settled = x->as_bool() && hash_ok;
        if (!r.stamp_settled) poll_save_due_ = true;
        if (const auto* x = v.find("importer_version")) r.importer_version = static_cast<std::uint32_t>(x->as_int());
        if (const auto* x = v.find("key_version"); x != nullptr && x->type() == core::json::Type::Int) r.key_version = static_cast<std::uint32_t>(x->as_int());
        if (const auto* x = v.find("settings"); x != nullptr && x->type() == core::json::Type::String) { r.import_settings = x->as_string(); r.import_settings_known = true; }
        if (const auto* x = v.find("kind")) for (int k = 0; k <= static_cast<int>(Kind::Other); ++k) if (kind_name(static_cast<Kind>(k)) == x->as_string()) r.kind = static_cast<Kind>(k);
        // stored below the cache ("intermediate/<xx>/<hash>"), so a project opened from another directory or copied finds them
        if (const auto* x = v.find("intermediate_dir")) {
            const std::string& stored = x->as_string();
            const std::size_t at = stored.rfind("intermediate/");
            r.intermediate_dir = at == std::string::npos ? stored : platform::join(cache_dir(), stored.substr(at));
        }
        if (const auto* x = v.find("files")) for (const auto& f : x->as_array()) r.intermediate_files.push_back(f.as_string());
        if (const auto* x = v.find("deps")) for (const auto& d : x->as_array()) r.dependencies.push_back(d.as_string());
        if (const auto* x = v.find("imported")) r.imported = x->as_bool();
        if (const auto* x = v.find("error")) r.error = x->as_string();
        if (!r.imported && r.error.empty()) ask_import_locked(r.id, true, nullptr);  // an import the program that queued it never finished
        if (const auto* x = v.find("metadata")) r.metadata = *x;
        if (const auto* x = v.find("tool_issues"); x != nullptr && x->type() == core::json::Type::Object)
            for (const auto& [tool, reasons] : x->as_object()) {
                ToolIssues t{tool, {}};
                if (reasons.type() == core::json::Type::Array)
                    for (const auto& reason : reasons.as_array()) if (reason.type() == core::json::Type::String) t.reasons.push_back(reason.as_string());
                if (!t.reasons.empty()) r.tool_issues.push_back(std::move(t));
            }
        // the manifest's list wins; an entry that lost it (a tool rewrote the manifest) gets back the names the import gave, kept in the index
        const ManifestEntry* e = std::as_const(manifest_).find(r.id);
        if (e != nullptr && e->path != r.path) e = nullptr;  // the id is another source's entry: nothing passes between them
        if (e != nullptr && !e->subassets.empty()) {
            r.subassets = e->subassets;
        } else if (const auto* x = v.find("subassets")) {
            std::vector<std::string> names;
            for (const auto& s : x->as_array()) names.push_back(s.as_string());
            r.subassets = subassets_named(r.id, names);
            if (e != nullptr && !r.subassets.empty()) { manifest_.find(r.id)->subassets = r.subassets; ++subassets_restored_; }
        } else if (e != nullptr && r.imported && r.kind == Kind::Model) {
            ask_import_locked(r.id, true, nullptr);  // an index from before it kept the names
        }
        records_.push_back(std::move(r));
    }
    if (const core::json::Value* arr2 = root.find("replaced"); arr2 != nullptr && arr2->type() == core::json::Type::Array) {
        for (const core::json::Value& v : arr2->as_array()) {
            const auto* was = v.find("was");
            const auto* now = v.find("now");
            const auto* path = v.find("path");
            if (was == nullptr || now == nullptr || path == nullptr) continue;
            ReplacedId x{AssetId::parse(was->as_string()), AssetId::parse(now->as_string()), path->as_string(), {}};
            if (const auto* subs = v.find("subassets")) {
                for (const auto& sub : subs->as_array()) {
                    const auto* n = sub.find("name");
                    const auto* i = sub.find("id");
                    if (n != nullptr && i != nullptr) x.subassets.push_back(SubAsset{n->as_string(), AssetId::parse(i->as_string())});
                }
            }
            if (x.was.valid() && x.now.valid()) replaced_.push_back(std::move(x));
        }
    }
    return true;  // read_lists and refresh_parts publish once all parts and their folders have been checked
}

namespace {
bool same_json(const core::json::Value& a, const core::json::Value& b) noexcept {
    if (a.type() != b.type()) return false;
    switch (a.type()) {
        case core::json::Type::Null: return true;
        case core::json::Type::Bool: return a.as_bool() == b.as_bool();
        case core::json::Type::Int: return a.is_unsigned_int() == b.is_unsigned_int() && (a.is_unsigned_int() ? a.as_uint() == b.as_uint() : a.as_int() == b.as_int());
        case core::json::Type::Double: return a.as_double() == b.as_double();
        case core::json::Type::String: return a.as_string() == b.as_string();
        case core::json::Type::Array: {
            const auto& x = a.as_array();
            const auto& y = b.as_array();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (!same_json(x[i], y[i])) return false;
            return true;
        }
        case core::json::Type::Object: {
            const auto& x = a.as_object();
            const auto& y = b.as_object();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (x[i].first != y[i].first || !same_json(x[i].second, y[i].second)) return false;
            return true;
        }
    }
    return false;
}
bool same_subassets(const std::vector<SubAsset>& a, const std::vector<SubAsset>& b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) if (a[i].name != b[i].name || a[i].id != b[i].id) return false;
    return true;
}
bool same_record(const AssetRecord& a, const AssetRecord& b) noexcept {
    return a.id == b.id && a.path == b.path && a.kind == b.kind && a.content_hash == b.content_hash &&
           a.size == b.size && a.modified_ns == b.modified_ns && a.changed_ns == b.changed_ns && a.stamp_settled == b.stamp_settled && a.importer_version == b.importer_version && a.key_version == b.key_version &&
           a.import_settings == b.import_settings && a.import_settings_known == b.import_settings_known &&
           a.intermediate_dir == b.intermediate_dir && a.intermediate_files == b.intermediate_files &&
           a.dependencies == b.dependencies && same_subassets(a.subassets, b.subassets) &&
           a.imported == b.imported && a.in_flight == b.in_flight && a.missing_intermediates == b.missing_intermediates && a.error == b.error &&
           same_json(a.metadata, b.metadata) && a.tool_issues == b.tool_issues && a.rebases_from == b.rebases_from;
}
}  // namespace

static std::uint64_t record_bytes(const AssetRecord& r) {
    std::uint64_t bytes = sizeof r + core::held_bytes(r.path) + core::held_bytes(r.import_settings) + core::held_bytes(r.intermediate_dir) + core::held_bytes(r.error) + r.metadata.held_bytes() +
                          core::held_bytes(r.intermediate_files) + core::held_bytes(r.dependencies) + core::held_bytes(r.subassets);
    for (const std::string& s : r.intermediate_files) bytes += core::held_bytes(s);
    for (const std::string& s : r.dependencies) bytes += core::held_bytes(s);
    for (const SubAsset& s : r.subassets) bytes += core::held_bytes(s.name);
    bytes += core::held_bytes(r.tool_issues);
    for (const ToolIssues& t : r.tool_issues) {
        bytes += core::held_bytes(t.tool) + core::held_bytes(t.reasons);
        for (const std::string& s : t.reasons) bytes += core::held_bytes(s);
    }
    return bytes;
}

std::shared_ptr<const AssetRecord> Database::make_snapshot(const AssetRecord& r) {
    core::MemoryShare held(asset_index_bytes());
    held.set(2 * record_bytes(r));  // the snapshot and the record it was made from
    auto counter = live_snapshots_;
    counter->fetch_add(1, std::memory_order_relaxed);
    return std::shared_ptr<const AssetRecord>(new AssetRecord(r), [counter = std::move(counter), held = std::move(held)](const AssetRecord* p) {
        delete p;
        counter->fetch_sub(1, std::memory_order_relaxed);
    });
}

void Database::publish_manifest_locked() {
    manifest_.refresh_part_indices();
    published_manifest_ = std::make_shared<const Manifest>(manifest_);
}

namespace detail {
namespace {
std::mutex g_save_index_pause_mutex;
void (*g_save_index_pause_fn)(void*) = nullptr;
void* g_save_index_pause_user = nullptr;
void (*g_merge_index_pause_fn)(void*) = nullptr;
void* g_merge_index_pause_user = nullptr;
}  // namespace
void set_save_index_pause(void (*fn)(void*), void* user) {
    const std::lock_guard lock(g_save_index_pause_mutex);
    g_save_index_pause_fn = fn;
    g_save_index_pause_user = user;
}
void set_merge_index_pause(void (*fn)(void*), void* user) {
    const std::lock_guard lock(g_save_index_pause_mutex);
    g_merge_index_pause_fn = fn;
    g_merge_index_pause_user = user;
}
namespace {
void pause_at(void (*const& fn)(void*), void* const& user) {
    void (*call)(void*) = nullptr;
    void* with = nullptr;
    {
        const std::lock_guard lock(g_save_index_pause_mutex);
        call = fn;
        with = user;
    }
    if (call != nullptr) call(with);
}
}  // namespace
}  // namespace detail

// All of it anew, for a change of the whole list; a pass publishes what it touched.
void Database::publish_all_locked() {
    ++index_generation_;
    std::unordered_map<std::uint64_t, std::shared_ptr<const AssetRecord>> by_id;
    by_id.reserve(published_.size());
    for (const auto& p : published_) if (p) by_id.emplace(p->id.value, p);
    published_.clear();
    path_index_.clear();
    folded_index_.clear();
    id_index_.clear();
    part_index_.clear();
    for (std::size_t i = 0; i < records_.size(); ++i) {
        const auto it = by_id.find(records_[i].id.value);
        published_.push_back(it != by_id.end() && same_record(*it->second, records_[i]) ? it->second : make_snapshot(records_[i]));
        index_record_locked(i, true);
    }
    touched_records_.clear();
    records_moved_ = manifest_touched_ = false;
    publish_manifest_locked();
}

void Database::publish_touched_locked() {
    if (!touched_records_.empty() || std::exchange(records_moved_, false)) ++index_generation_;
    for (const std::uint32_t at : touched_records_) {
        if (at >= records_.size() || (published_[at] && same_record(*published_[at], records_[at]))) continue;
        index_parts_locked(at, false);
        published_.set(at, make_snapshot(records_[at]));
        index_parts_locked(at, true);
    }
    touched_records_.clear();
    if (std::exchange(manifest_touched_, false)) publish_manifest_locked();
}

bool Database::lock_index(platform::FileLock& lock, bool wait) const {
    const std::string file = platform::join(cache_dir(), "index.lock");
    bool busy = false;
    if (lock.acquire(file, &busy)) return true;
    // another writer holds it for the milliseconds of one write: every 10 ms for at most 1 s
    for (int i = 0; wait && busy && i < 100; ++i) {
        platform::sleep_ns(10'000'000);
        if (lock.acquire(file, &busy)) return true;
    }
    return false;
}

namespace {
core::json::Value record_to_json(const AssetRecord& r) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("id", Value(r.id.str()));
    o.emplace_back("path", Value(r.path));
    o.emplace_back("hash", Value(r.content_hash.hex()));
    o.emplace_back("size", Value(r.size));
    o.emplace_back("modified", Value(static_cast<std::int64_t>(r.modified_ns)));
    if (r.changed_ns != 0) o.emplace_back("changed", Value(r.changed_ns));
    if (r.stamp_settled) o.emplace_back("settled", Value(true));
    o.emplace_back("importer_version", Value(static_cast<std::int64_t>(r.rebases_from.value_or(r.importer_version))));
    if (r.key_version != 0) o.emplace_back("key_version", Value(static_cast<std::int64_t>(r.key_version)));
    if (r.import_settings_known) o.emplace_back("settings", Value(r.import_settings));
    o.emplace_back("kind", Value(std::string(kind_name(r.kind))));
    const std::size_t below = r.intermediate_dir.rfind("intermediate/");
    o.emplace_back("intermediate_dir", Value(below == std::string::npos ? r.intermediate_dir : r.intermediate_dir.substr(below)));
    core::json::Array files;
    for (const std::string& f : r.intermediate_files) files.emplace_back(f);
    o.emplace_back("files", Value(std::move(files)));
    if (!r.dependencies.empty()) {
        core::json::Array deps;
        for (const std::string& d : r.dependencies) deps.emplace_back(d);
        o.emplace_back("deps", Value(std::move(deps)));
    }
    o.emplace_back("imported", Value(r.imported && !r.in_flight));  // one that never ends runs again at the next open
    core::json::Array subs;
    for (const SubAsset& s : r.subassets) subs.emplace_back(s.name);
    o.emplace_back("subassets", Value(std::move(subs)));
    if (!r.error.empty()) o.emplace_back("error", Value(r.error));
    if (!r.metadata.is_null()) o.emplace_back("metadata", r.metadata);
    if (!r.tool_issues.empty()) {
        core::json::Object tools;
        for (const ToolIssues& t : r.tool_issues) {
            core::json::Array reasons;
            for (const std::string& reason : t.reasons) reasons.emplace_back(reason);
            tools.emplace_back(t.tool, Value(std::move(reasons)));
        }
        o.emplace_back("tool_issues", Value(std::move(tools)));
    }
    return Value(std::move(o));
}

core::json::Value build_index_json(const Database::Published& recs, std::span<const ReplacedId> replaced) {
    using core::json::Value;
    core::json::Array arr;
    for (const auto& r : recs) arr.emplace_back(record_to_json(*r));
    core::json::Object root;
    root.emplace_back("version", Value(2));
    root.emplace_back("records", Value(std::move(arr)));
    if (!replaced.empty()) {
        core::json::Array gone;
        for (const ReplacedId& x : replaced) {
            core::json::Array subs;
            for (const SubAsset& sub : x.subassets) subs.emplace_back(core::json::Object{{"name", Value(sub.name)}, {"id", Value(sub.id.str())}});
            gone.emplace_back(core::json::Object{{"was", Value(x.was.str())}, {"now", Value(x.now.str())}, {"path", Value(x.path)}, {"subassets", Value(std::move(subs))}});
        }
        root.emplace_back("replaced", Value(std::move(gone)));
    }
    return Value(std::move(root));
}
}  // namespace

bool Database::save_index_records(const Published& recs, std::span<const ReplacedId> replaced, IndexWrite how) const {
    if (!platform::create_directories(cache_dir())) return false;
    // the lock first: a writer that skips while it is busy serialises nothing
    platform::FileLock index_lock;
    if (platform::read_only_root(cache_dir()).empty() && !lock_index(index_lock, how == IndexWrite::Wait)) {
        if (how == IndexWrite::Skip) return false;
        core::emit(core::Severity::Warning, "assets", platform::join(cache_dir(), "index.lock") + " stayed busy or could not be taken: the index is written without it");
    }
    if (!platform::write_text(platform::join(cache_dir(), "index.json"), core::json::write(build_index_json(recs, replaced)))) return false;
    wrote_index_.store(true, std::memory_order_release);
    return true;
}

bool Database::write_index_view_locked(const Published& recs, std::span<const ReplacedId> replaced, std::uint64_t generation, IndexWrite how) const {
    if (generation < written_index_generation_ || only_reads_) return true;
    if (!save_index_records(recs, replaced, how)) return false;
    index_view_written_locked(generation);
    return true;
}

void Database::index_view_written_locked(std::uint64_t generation) const {
    written_index_generation_ = generation;
    std::erase_if(merged_index_generations_, [&](const auto& m) { return m.second <= generation; });
}

bool Database::merged_after_locked(std::uint64_t generation) const {
    return std::any_of(merged_index_generations_.begin(), merged_index_generations_.end(), [&](const auto& m) { return m.second > generation; });
}

bool Database::save_index_generation(const Published& recs, std::span<const ReplacedId> replaced, std::uint64_t generation, IndexWrite how) const {
    const std::lock_guard wlock(index_write_mutex_);
    return write_index_view_locked(recs, replaced, generation, how);
}

bool Database::write_index_locked() {
    for (bool first = true;; first = false) {
        bool write_index = false, remove_index = false;
        std::uint64_t generation = 0;
        Published snapshot;
        std::vector<ReplacedId> replaced;
        {
            const std::unique_lock lock(records_mutex_);
            generation = index_generation_;
            // without an index or a record there is nothing to write; an index this object wrote goes, any other stays
            if (!indexed_.load(std::memory_order_acquire) && records_.empty()) {
                remove_index = wrote_index_.load(std::memory_order_acquire);
            } else {
                snapshot = published_;
                replaced = replaced_;
                write_index = true;
            }
        }
        if (first) detail::pause_at(detail::g_save_index_pause_fn, detail::g_save_index_pause_user);
        const std::lock_guard wlock(index_write_mutex_);
        if (merged_after_locked(generation)) continue;  // the lookup path wrote a record this view lacks: take the view again
        if (remove_index) {
            if (generation < written_index_generation_) return true;
            const std::string file = platform::join(cache_dir(), "index.json");
            if (!platform::exists(file)) return true;
            if (!platform::remove_file(file)) return false;
            wrote_index_.store(false, std::memory_order_release);
            index_view_written_locked(generation);
            return true;
        }
        if (!write_index) return true;
        return write_index_view_locked(snapshot, replaced, generation, IndexWrite::Wait);
    }
}

bool Database::save_index() {
    const std::unique_lock poll_lock(poll_mutex_);
    return write_index_locked();
}

void Database::forget_manifest_disk() {
    const std::unique_lock lock(records_mutex_);
    manifest_.forget_disk();
    publish_manifest_locked();
}

bool Database::save() {
    const std::unique_lock poll_lock(poll_mutex_);
    const bool ok_m = write_manifest();
    return write_index_locked() && ok_m;  // the index after a refused manifest too: it alone holds the ids of what came since
}

// One record into the index on disk, without waiting: the rest of the file stays, and no whole view counts as written.
void Database::merge_index_record(const AssetRecord& rec, const Published& view, std::span<const ReplacedId> replaced, std::uint64_t generation) const {
    using core::json::Type;
    using core::json::Value;
    if (read_only_content()) return;
    if (!owner_lock_.held()) {  // an editor holds the project's index
        platform::FileLock owner;
        bool busy = false;
        if (!owner.acquire(platform::join(cache_dir(), "editor.lock"), &busy) && busy) return;
    }
    detail::pause_at(detail::g_merge_index_pause_fn, detail::g_merge_index_pause_user);
    const std::lock_guard wlock(index_write_mutex_);
    if (generation <= written_index_generation_) return;  // a whole view written since holds the record
    if (const auto it = merged_index_generations_.find(rec.id.value); it != merged_index_generations_.end() && it->second > generation) return;
    platform::FileLock index_lock;
    if (!platform::create_directories(cache_dir()) || !lock_index(index_lock, false)) return;
    const std::string file = platform::join(cache_dir(), "index.json");
    if (!platform::exists(file)) {
        if (merged_after_locked(generation) || !platform::write_text(file, core::json::write(build_index_json(view, replaced)))) return;
        wrote_index_.store(true, std::memory_order_release);
        index_view_written_locked(generation);
        return;
    }
    std::string text;
    Value root;
    core::json::ParseError err;
    if (!platform::read_text(file, text) || !core::json::parse(text, root, err) || root.type() != Type::Object) return;
    const Value* version = root.find("version");
    if (version != nullptr && (version->type() != Type::Int || version->as_int() > 2)) return;
    if (version == nullptr) root.as_object().emplace(root.as_object().begin(), "version", Value(2));
    const std::string id = rec.id.str();
    const auto holds = [](const Value& entry, std::string_view key, std::string_view text_value) {
        const Value* v = entry.type() == Type::Object ? entry.find(key) : nullptr;
        return v != nullptr && v->type() == Type::String && v->as_string() == text_value;
    };
    bool found = false;
    for (auto& [key, value] : root.as_object()) {
        if (key == "version") value = Value(2);
        if (key != "records" || value.type() != Type::Array) continue;
        found = true;
        core::json::Array& arr = value.as_array();
        const auto same = [&](const Value& entry) { return holds(entry, "id", id) || holds(entry, "path", rec.path); };
        const auto at = std::find_if(arr.begin(), arr.end(), same);
        if (at == arr.end()) { arr.push_back(record_to_json(rec)); continue; }
        *at = record_to_json(rec);
        arr.erase(std::remove_if(std::next(at), arr.end(), same), arr.end());
    }
    if (!found || !platform::write_text(file, core::json::write(root))) return;
    wrote_index_.store(true, std::memory_order_release);
    merged_index_generations_[rec.id.value] = generation;
}

bool Database::save_manifest() {
    const std::unique_lock poll_lock(poll_mutex_);
    return write_manifest();
}

// A copy is written, so no reader of a record waits for the disk; a change made meanwhile stays this object's for the next save.
bool Database::write_manifest() {
    const std::lock_guard write_lock(manifest_write_mutex_);
    std::shared_ptr<const Manifest> held;
    std::uint64_t taken = 0;
    {
        const std::unique_lock lock(records_mutex_);
        publish_manifest_locked();
        held = published_manifest_;
        taken = ++manifest_taken_;
    }
    Manifest copy = *held;
    const bool ok = write_manifest_copy(copy, taken);
    const std::unique_lock lock(records_mutex_);
    if (ok && published_manifest_ == held) {
        manifest_ = std::move(copy);
        publish_manifest_locked();
    } else if (ok) {
        manifest_.took(copy);
    }
    return ok;
}

// Under manifest_write_mutex_. A newer copy on the disk holds all this one changed: an older value never goes over it.
bool Database::write_manifest_copy(Manifest& copy, std::uint64_t taken) const {
    if (taken < manifest_written_) return true;
    if (!manifest_writable() || !copy.save(&project())) return false;
    manifest_written_ = taken;
    return true;
}

std::function<bool()> Database::saver(Written what) {
    struct Taken { Manifest manifest; Published records; std::vector<ReplacedId> replaced; std::uint64_t number = 0, generation = 0; bool index = false; };
    const auto taken = std::make_shared<Taken>();
    {
        const std::shared_lock lock(records_mutex_);
        if (what == Written::Both) {
            taken->manifest = manifest_;
            taken->number = ++manifest_taken_;
        }
        taken->index = indexed_.load(std::memory_order_acquire) || !records_.empty();
        if (taken->index) { taken->records = published_; taken->replaced = replaced_; taken->generation = index_generation_; }
    }
    return [this, taken] {
        bool listed = true;
        if (taken->number != 0) {
            const std::lock_guard write_lock(manifest_write_mutex_);
            listed = write_manifest_copy(taken->manifest, taken->number);
            if (listed && manifest_written_ == taken->number) {
                const std::unique_lock lock(records_mutex_);
                manifest_.took(taken->manifest);
            }
        }
        detail::pause_at(detail::g_save_index_pause_fn, detail::g_save_index_pause_user);
        if (!taken->index) return listed;
        const std::lock_guard wlock(index_write_mutex_);
        // the lookup path wrote a record this view lacks: the next save takes a view with it
        return (merged_after_locked(taken->generation) || taken->generation < written_index_generation_ || write_index_view_locked(taken->records, taken->replaced, taken->generation, IndexWrite::Wait)) && listed;
    };
}

std::vector<std::string> Database::paths_of(Kind kind) const {
    const std::shared_lock lock(records_mutex_);
    std::vector<std::string> out;
    for (const AssetRecord& r : records_) if (r.kind == kind) out.push_back(r.path);
    return out;
}

std::vector<std::string> Database::unlisted_sources() const {
    const std::vector<std::string> ignore = ignore_patterns();
    std::vector<std::pair<std::string, platform::FileInfo>> files;
    // the folder is walked without the lock, so no reader of the records waits for the disk
    if (std::string dir, error; project().inside("assets", dir, error)) list_recursive(project(), "assets/", dir, {}, files, &ignore, bare_packages());
    const std::shared_lock lock(records_mutex_);
    add_package_files(files, ignore);
    std::set<std::string_view> listed;
    for (const ManifestEntry& e : manifest_.entries()) listed.insert(e.path);
    std::vector<std::string> out;
    for (const auto& [rel, fi] : files) if (!is_settings_file(rel) && !listed.contains(rel)) out.push_back(rel);
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> Database::entries_without_source() const {
    std::vector<std::string> out;
    {
        const std::shared_lock lock(records_mutex_);
        for (const ManifestEntry& e : manifest_.entries()) out.push_back(e.path);
    }
    Standing standing(project());
    std::erase_if(out, [&](const std::string& path) { return standing.holds(path); });
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

namespace {
constexpr std::string_view kUnlistedHead = " below assets/ ha";
constexpr std::string_view kUnlistedTail = "no entry in assets.manifest.json";
// at most 20 paths, then how many more
std::string path_list(const std::vector<std::string>& paths) {
    std::string out;
    for (std::size_t i = 0; i < paths.size() && i < 20; ++i) out += (i == 0 ? "" : ", ") + paths[i];
    if (paths.size() > 20) out += " and " + std::to_string(paths.size() - 20) + " more";
    return out + ".";
}
// a byte no shell of the three splits or expands outside quotes; ~ only after the first byte
bool plain_byte(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '.' || c == '_' || c == '-' || c == ':' || c == '+' || c == '~' || u >= 0x80;
}
}  // namespace

std::string shell_word(std::string_view text) {
    if (text.empty()) return ".";
    if (text.front() != '~' && std::ranges::all_of(text, plain_byte)) return std::string(text);
    if (text.find_first_of("\"$`\\%!") == std::string_view::npos) return "\"" + std::string(text) + "\"";
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

std::string listing_command(std::string_view root) { return "jage assets scan --project " + shell_word(platform::normalize(root)); }

std::string unlisted_refusal(const Database& db) {
    const std::vector<std::string> unlisted = db.unlisted_sources();
    if (unlisted.empty()) return {};
    std::string text = std::to_string(unlisted.size()) + (unlisted.size() == 1 ? " source" : " sources") + std::string(kUnlistedHead) + (unlisted.size() == 1 ? "s " : "ve ") + std::string(kUnlistedTail) + ": " + path_list(unlisted);
    text += " A build assigns no asset ids: list them with \"" + listing_command(db.root()) +
            "\" (in the editor: Rescan in the Assets panel, command asset.scan), then commit assets.manifest.json. A file that is no asset belongs in assets/.ignore.";
    const std::vector<std::string> gone = db.entries_without_source();
    if (!gone.empty())
        text += " " + std::to_string(gone.size()) + (gone.size() == 1 ? " entry names" : " entries name") + " a source that is not there: " + path_list(gone) +
                " A file moved outside the working copy that imported it keeps its id when the entry's path is edited to the new path before the scan.";
    return text;
}

bool is_unlisted_refusal(std::string_view text) noexcept {
    const std::size_t head = text.find(kUnlistedHead);
    return head != std::string_view::npos && text.find(kUnlistedTail, head + kUnlistedHead.size()) != std::string_view::npos;
}

Database::Contents Database::contents() const {
    const std::shared_lock lock(records_mutex_);
    return {published_, published_manifest_, path_index_, id_index_, folded_index_, folders_, revision(), folders_revision(), tools_};
}
std::shared_ptr<const std::vector<PackageTools>> Database::tools() const {
    const std::shared_lock lock(records_mutex_);
    return tools_;
}

std::shared_ptr<const AssetRecord> Database::find(AssetId id) const noexcept {
    const std::shared_lock lock(records_mutex_);
    const std::size_t at = record_of_locked(id);
    return at != SharedIndex::npos ? published_[at] : nullptr;
}
bool Database::try_published(AssetId id, std::shared_ptr<const AssetRecord>& out) const noexcept {
    const std::shared_lock lock(records_mutex_, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    const auto resolved = manifest_.resolve(id);
    auto at = record_of_locked(resolved);
    if (at == SharedIndex::npos && !indexed_.load(std::memory_order_acquire)) return false;
    if (at == SharedIndex::npos) {
        const auto* file = manifest_.find_part(resolved).first;
        if (file) at = record_of_locked(file->id);
    }
    out = at == SharedIndex::npos ? nullptr : published_[at];
    return true;
}

void Database::index_parts_locked(std::size_t at, bool there) {
    if (const auto& record = published_[at]) for (const SubAsset& part : record->subassets) {
        if (there) part_index_.add(part.id.value, at);
        else part_index_.remove(part.id.value, at);
    }
}

std::size_t Database::owner_of_locked(AssetId id) const {
    return part_index_.find(id.value, [&](std::size_t i) {
        part_records_compared_.fetch_add(1, std::memory_order_relaxed);
        return std::ranges::any_of(published_[i]->subassets, [&](const SubAsset& s) { return s.id == id; });
    });
}

std::shared_ptr<const AssetRecord> Database::find_subasset_owner(AssetId id) const noexcept {
    const std::shared_lock lock(records_mutex_);
    const std::size_t at = owner_of_locked(manifest_.resolve(id));
    return at != SharedIndex::npos ? published_[at] : nullptr;
}
std::shared_ptr<const AssetRecord> Database::find_path(std::string_view relative) const noexcept {
    const std::shared_lock lock(records_mutex_);
    paths_compared_.fetch_add(1, std::memory_order_relaxed);
    const std::size_t at = record_at_locked(relative);
    return at != SharedIndex::npos ? published_[at] : nullptr;
}

std::string Database::canonical_path(std::string_view reference) const {
    std::string path = platform::normalize(reference);
    const std::shared_lock lock(records_mutex_);
    paths_compared_.fetch_add(1, std::memory_order_relaxed);
    if (record_at_locked(path) != SharedIndex::npos) return path;
#if defined(_WIN32) || defined(__APPLE__)
    paths_compared_.fetch_add(1, std::memory_order_relaxed);
    // the smallest record path of that folding
    const std::string folded = folded_path(path);
    const std::string* named = nullptr;
    folded_index_.each(path_key(folded), [&](std::size_t i) { if (folded_path(records_[i].path) == folded && (named == nullptr || records_[i].path < *named)) named = &records_[i].path; });
    if (named != nullptr) return *named;
#endif
    return path;
}

std::string Database::expected_path_locked(AssetId id) const {
    const AssetId resolved = manifest_.resolve(id);
    if (const ManifestEntry* e = manifest_.find(resolved)) return platform::join(assets_dir(), e->path);
    if (const auto [e, part] = manifest_.find_part(resolved); e != nullptr) return platform::join(assets_dir(), e->path) + " (" + part->name + ")";
    return platform::join(root_, "assets.manifest.json");
}

std::string Database::expected_path(AssetId id) const {
    const std::shared_lock lock(records_mutex_);
    return expected_path_locked(id);
}

bool Database::awaits_import(AssetId id) const {
    const std::shared_lock lock(records_mutex_);
    const AssetId resolved = manifest_.resolve(id);
    const ManifestEntry* entry = manifest_.find(resolved);
    for (const ManifestEntry& e : manifest_.entries()) {
        if (entry != nullptr) break;
        if (std::ranges::any_of(e.subassets, [&](const SubAsset& s) { return s.id == resolved; })) entry = &e;
    }
    if (entry == nullptr) return false;
    const std::size_t at = record_of_locked(entry->id);
    const std::lock_guard stood(stood_mutex_);
    if (incomplete_reported_.contains(entry->id.value)) return false;
    return checking_.contains(entry->id.value) || at == SharedIndex::npos || (!records_[at].imported && records_[at].error.empty());
}

void Database::report_missing(AssetId id, AssetRequester requester) const {
    if (!id.valid()) return;
    AssetId resolved = id;
    std::string path, stale, file, part;
    bool listed = false, indexed = false;
    {
        const std::shared_lock lock(records_mutex_);
        resolved = manifest_.resolve(id);
        const ManifestEntry* entry = manifest_.find(resolved);
        if (entry == nullptr)
            if (const auto [owner, sub] = manifest_.find_part(resolved); owner != nullptr) { entry = owner; part = sub->name; }
        if (entry != nullptr) {
            {
                const std::lock_guard stood(stood_mutex_);
                if (incomplete_reported_.contains(entry->id.value)) return;
            }
            file = checked_file(entry->path);
            indexed = std::ranges::any_of(published_, [&](const auto& r) { return r->id == entry->id && (part.empty() || std::ranges::any_of(r->subassets, [&](const SubAsset& s) { return s.id == resolved; })); });
        }
        path = expected_path_locked(resolved);
        listed = manifest_.find(resolved) != nullptr || path != platform::join(root_, "assets.manifest.json");
        for (const ReplacedId& x : replaced_) {
            if (x.was == resolved) stale = x.path + ", now " + x.now.str();
            for (const SubAsset& sub : x.subassets) if (sub.id == resolved) stale = x.path + " (" + sub.name + "), now " + AssetId::sub(x.now, sub.name).str();
            if (!stale.empty()) break;
        }
    }
    const std::string who = requester.describe();
    {
        const std::lock_guard lock(missing_mutex_);
        if (!missing_reported_.emplace(resolved.value, who).second) return;
    }
    const std::string where = !stale.empty() ? "a former index id of " + stale + " in the manifest: re-point the reference (jage assets scan lists them)"
                                             : (listed ? "expected " : "no entry in ") + path;
    const std::string note = platform::mount_miss_note(root_);
    if (stale.empty() && !file.empty() && platform::exists(file)) {
        const std::string what = !indexed ? " is not in the asset index though its file is there: " + path + "; jage assets scan reads it"
                                 : part.empty() ? " is there and does not hold what was asked for: " + path
                                                : " is a part of a file and not a file of its own: " + path;
        core::emit(core::Severity::Warning, "assets", "asset " + resolved.str() + what + (who.empty() ? std::string() : " (requested by " + who + ")") + (note.empty() ? std::string() : "; " + note));
        return;
    }
    core::emit(core::Severity::Warning, "assets", "asset " + resolved.str() + " missing: " + where + (who.empty() ? std::string() : " (requested by " + who + ")") + (note.empty() ? std::string() : "; " + note));
}

void Database::report_missing_reference(std::string_view reference, AssetRequester requester) const {
    if (reference.empty()) return;
    if (reference.size() == 16) {
        if (const AssetId parsed = AssetId::parse(reference); parsed.valid()) {
            report_missing(parsed, requester);
            return;
        }
    }
    AssetId known_id{};
    {
        const std::shared_lock lock(records_mutex_);
        if (reference.starts_with("guid:")) {
            if (const ManifestEntry* e = manifest_.find_legacy(reference.substr(5))) known_id = e->id;
        } else if (const ManifestEntry* e = manifest_.find_path(reference)) {
            known_id = e->id;
        }
    }
    if (known_id.valid()) {
        report_missing(known_id, requester);
        return;
    }
    const std::string who = requester.describe();
    {
        const std::lock_guard lock(missing_mutex_);
        if (!missing_refs_reported_.emplace(std::string(reference), who).second) return;
    }
    const std::string manifest_path = platform::join(root_, "assets.manifest.json");
    const std::string detail = reference.starts_with("guid:")
        ? "no entry in " + manifest_path
        : "expected " + platform::join(assets_dir(), reference) + " (no entry in " + manifest_path + ")";
    const std::string note = platform::mount_miss_note(root_);
    core::emit(core::Severity::Warning, "assets",
               "asset " + std::string(reference) + " missing: " + detail +
               (who.empty() ? std::string() : " (requested by " + who + ")") + (note.empty() ? std::string() : "; " + note));
}

void Database::ensure_indexed() {
    if (indexed_.load(std::memory_order_acquire)) return;
    const std::unique_lock lock(records_mutex_);
    if (indexed_.load(std::memory_order_relaxed)) return;
    if (records_.empty()) {
        for (const ManifestEntry& e : manifest_.entries()) {
            if (!platform::exists(checked_file(e.path))) continue;
            AssetRecord r;
            r.id = e.id;
            r.path = e.path;
            r.modified_ns = -1;
            const Importer* imp = importer_for(e.path);
            r.kind = imp != nullptr ? imp->kind : Kind::Unknown;
            r.subassets = e.subassets;
            records_.push_back(std::move(r));
        }
        publish_all_locked();
    }
    indexed_.store(true, std::memory_order_release);
}

std::shared_ptr<const AssetRecord> Database::lookup(AssetId id, std::string* subasset_name, AssetRequester requester) {
    ensure_indexed();
    if (!id.valid()) return nullptr;
    AssetId resolved = id;
    {
        const std::shared_lock lock(records_mutex_);
        resolved = manifest_.resolve(id);
        if (const std::size_t at = record_of_locked(resolved); at != SharedIndex::npos) return published_[at];
        if (const std::size_t at = owner_of_locked(resolved); at != SharedIndex::npos) {
            if (subasset_name == nullptr) return nullptr;
            const auto& r = published_[at];
            *subasset_name = std::ranges::find(r->subassets, resolved, &SubAsset::id)->name;
            return r;
        }
    }
    report_missing(resolved, requester);
    return nullptr;
}

bool Database::wait_closes_cycle_locked(std::thread::id self, std::thread::id target_owner) const {
    if (target_owner == std::thread::id{}) return false;
    std::vector<std::thread::id> stack{target_owner};
    std::vector<std::thread::id> visited;
    while (!stack.empty()) {
        const std::thread::id cur = stack.back();
        stack.pop_back();
        if (cur == self) return true;
        if (std::find(visited.begin(), visited.end(), cur) != visited.end()) continue;
        visited.push_back(cur);
        const auto wit = waiting_for_.find(cur);
        if (wit == waiting_for_.end()) continue;
        for (const std::uint64_t asset_id : wit->second) {
            const auto next_in = inflight_.find(asset_id);
            if (next_in == inflight_.end()) continue;
            const std::thread::id next_owner = next_in->second->owner;
            if (next_owner != std::thread::id{}) stack.push_back(next_owner);
        }
    }
    return false;
}

void Database::pop_wait_locked(std::thread::id self, std::uint64_t asset_id) {
    if (const auto wit = waiting_for_.find(self); wit != waiting_for_.end()) {
        auto& vec = wit->second;
        for (auto it = vec.rbegin(); it != vec.rend(); ++it) {
            if (*it == asset_id) { vec.erase(std::next(it).base()); break; }
        }
        if (vec.empty()) waiting_for_.erase(wit);
    }
}

bool Database::import_single_flight(AssetId target_id, AssetRecord& out, const std::string& stale) {
    const std::thread::id self = std::this_thread::get_id();
    bool waited_poll = false;
    while (true) {
        AssetRecord work;
        core::json::Value settings;
        std::string default_licence;
        std::shared_ptr<jobs::Counter> poll_counter;
        {
            std::shared_lock rlock(records_mutex_);
            const AssetRecord* target = nullptr;
            if (const std::size_t at = record_of_locked(target_id); at != SharedIndex::npos) target = published_[at].get();
            if (target == nullptr) return false;
            if (target->imported && !target->intermediate_files.empty() && (stale.empty() || target->intermediate_dir != stale)) {
                out = *target;
                return true;
            }
            if ((waited_poll && !target->in_flight) || dropping_.load(std::memory_order_acquire)) {
                out = *target;
                return false;
            }
            std::unique_lock ilock(inflight_mutex_);
            if (const auto it = inflight_.find(target_id.value); it != inflight_.end()) {
                if (wait_closes_cycle_locked(self, it->second->owner)) {
                    ilock.unlock();
                    rlock.unlock();
                    core::emit(core::Severity::Warning, "assets", "reentrant import cycle refused for asset " + target_id.str());
                    return false;
                }
                if (it->second->from_poll) {
                    poll_counter = it->second->counter;
                    waiting_for_[self].push_back(target_id.value);
                } else {
                    rlock.unlock();
                    waiting_for_[self].push_back(target_id.value);
                    const core::LoadWait held("another reader importing an asset");
                    inflight_cv_.wait(ilock, [&] { return !inflight_.contains(target_id.value); });
                    pop_wait_locked(self, target_id.value);
                    ilock.unlock();
                    const std::shared_lock r2(records_mutex_);
                    const std::size_t at = record_of_locked(target_id);
                    if (at == SharedIndex::npos) return false;
                    out = *published_[at];
                    return out.imported && !out.intermediate_files.empty();
                }
            } else {
                auto entry = std::make_unique<InFlight>();
                entry->from_poll = false;
                entry->owner = self;
                inflight_.emplace(target_id.value, std::move(entry));
                work = *target;
                work.imported = false;
                if (const ManifestEntry* e = std::as_const(manifest_).find(work.id)) settings = e->settings;
                default_licence = std::string(manifest_.default_licence());
            }
        }
        if (poll_counter) {
            const core::LoadWait held("a scan importing an asset");
            jobs::wait(*poll_counter);
            {
                const std::lock_guard ilock(inflight_mutex_);
                pop_wait_locked(self, target_id.value);
            }
            {
                const std::unique_lock poll_lock(poll_mutex_);
                const std::unique_lock lock(records_mutex_);
                (void)apply_finished();
                publish_touched_locked();
                say_open_locked();
            }
            waited_poll = true;
            continue;
        }
        const std::string licence = licence_for_with_default(work.path, default_licence);
        bool restored = false;
        const std::uint32_t previous_version = work.importer_version;
        if (const auto pause = detail::import_pause.load()) pause(work.path);
        const bool ok = import_record_unlocked(work, settings, licence, restored);
        if (!ok && work.error.empty() && (!work.intermediate_files.empty() || work.missing_intermediates)) work.error = "could not import the source again";
        if (!ok && work.missing_intermediates) report_incomplete(work);
        bool imported_ok = false;
        AssetRecord imported_record;
        Published snapshot;
        std::vector<ReplacedId> replaced;
        std::uint64_t snapshot_generation = 0;
        RebaseRun moved;
        {
            const std::unique_lock lock(records_mutex_);
            const std::size_t idx = record_of_locked(work.id);
            if (idx != SharedIndex::npos) {
                if (!records_[idx].imported || records_[idx].intermediate_files.empty() || (!stale.empty() && records_[idx].intermediate_dir == stale)) {
                    if (ok) {
                        work.missing_intermediates = false;
                        work.tool_issues = records_[idx].tool_issues;
                        edit_record_locked(idx) = work;
                        mark_imported(work.id);
                        note_checked_locked(work.id, true);
                        ++applied_serial_;
                        for (const std::string& d : work.dependencies) fresh_readers_.emplace(d, Reader{applied_serial_, work.id});
                        // nobody polls a player's database: the copies are moved along here
                        const std::size_t waits = rebases_.size();
                        ask_rebase_locked(idx, previous_version);
                        if (rebases_.size() != waits) {
                            moved.models.push_back(std::move(rebases_.back()));
                            rebases_.pop_back();
                        }
                        if (const ManifestEntry* e = std::as_const(manifest_).find(work.id); e != nullptr && e->path == work.path && e->subassets.empty() && !work.subassets.empty()) {
                            manifest_.find(work.id)->subassets = work.subassets;
                            manifest_touched_ = true;
                        }
                        publish_touched_locked();
                        (restored ? imports_restored_ : imports_run_).fetch_add(1, std::memory_order_release);
                        revision_.fetch_add(1, std::memory_order_release);
                        imported_ok = true;
                        imported_record = records_[idx];
                        snapshot_generation = index_generation_;
                        snapshot = published_;
                        replaced = replaced_;
                    } else if (!work.error.empty()) {
                        AssetRecord& r = edit_record_locked(idx);
                        r.error = work.error;
                        r.imported = false;
                        publish_touched_locked();
                    }
                }
                out = records_[idx];
            } else {
                out = work;
            }
            {
                const std::lock_guard ilock(inflight_mutex_);
                inflight_.erase(work.id.value);
            }
            inflight_cv_.notify_all();
        }
        if (!moved.models.empty()) {
            // read and written without the lock: other threads look assets up meanwhile
            do {
                moved.models.front().stale = false;
                moved.files.clear();
                moved.at = 0;
                moved.records = snapshot;
                moved.look(project(), dropping_);
                (void)moved.write(project(), kNoEnd);
            } while (moved.models.front().stale && !dropping_.load(std::memory_order_acquire));
            const std::unique_lock lock(records_mutex_);
            end_rebase_locked(moved);
            publish_touched_locked();
            if (const std::size_t at = record_of_locked(work.id); at != SharedIndex::npos) out = imported_record = records_[at];
            snapshot = published_;
            snapshot_generation = index_generation_;
        }
        if (imported_ok) merge_index_record(imported_record, snapshot, replaced, snapshot_generation);
        if (!stale.empty() && !work.error.empty()) core::emit(core::Severity::Warning, "assets", work.path + " or a file it reads changed and does not import: " + work.error);
        return out.imported && !out.intermediate_files.empty();
    }
}

namespace {
// With only the main worker, a job can run inline on the submitting frame.
class AssetReader {
public:
    ~AssetReader() {
        if (!thread_.joinable) return;
        { const std::lock_guard lock(mutex_); stopping_ = true; }
        wake_.notify_one();
        const core::LoadWait held("closing the asset reader");
        platform::join_thread(thread_);
    }
    bool post(std::function<void()> read) {
        const std::lock_guard lock(mutex_);
        if (!thread_.joinable && !platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes,
                [](void* data) { static_cast<AssetReader*>(data)->run(); }, this, thread_)) return false;
        queue_.emplace_back([read = std::move(read), marks = platform::CallMarks::current(), time = platform::folder_time()] {
            const platform::FolderTimeScope submitted(time);
            const platform::CallMarksScope caller(marks);
            read();
        });
        wake_.notify_one();
        return true;
    }
private:
    void run() {
        const jobs::BackgroundScope background;
        for (;;) {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return;
            auto read = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            read();
        }
    }
    platform::ThreadHandle thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::function<void()>> queue_;
    bool stopping_ = false;
};
}  // namespace

bool Database::read_in_background(Database* live, std::function<void()> read) {
    if (live) {
        ++live->reads_->pending;
        read = [reads = live->reads_, task = std::move(read)] {
            {
                const std::shared_lock gate(reads->mutex);
                if (!reads->closed) task();
            }
            --reads->pending;
        };
    }
    if (jobs::worker_count() > 1) {
        jobs::JobDesc job{"read-asset", "assets", std::move(read)};
        job.background = true;
        job.top_level = true;
        jobs::run(std::move(job));
        return true;
    }
    static AssetReader reader;
    if (reader.post(std::move(read))) return true;
    if (live) --live->reads_->pending;
    return false;
}

void Database::mark_imported(AssetId id) {
    const std::lock_guard lock(stood_mutex_);
    incomplete_reported_.erase(id.value);
    stood_.insert(id.value);
}

void Database::invalidate_intermediates_locked(std::size_t at) {
    AssetRecord& r = edit_record_locked(at);
    r.imported = false;
    r.missing_intermediates = true;
    const std::lock_guard lock(stood_mutex_);
    stood_.erase(r.id.value);
}

void Database::report_incomplete(const AssetRecord& r) {
    {
        const std::lock_guard lock(stood_mutex_);
        if (!incomplete_reported_.insert(r.id.value).second) return;
    }
    core::emit(core::Severity::Error, "assets", "assets/" + r.path + ": missing intermediate files: " + r.error);
}

std::vector<std::string> Database::missing_intermediates() const {
    IntermediateFiles files;
    std::vector<std::string> paths;
    const auto snapshot = contents();
    for (const auto& ptr : snapshot.records) {
        const AssetRecord& r = *ptr;
        if (r.missing_intermediates || (r.imported && !files.complete(r))) paths.push_back(r.path);
    }
    return paths;
}

bool Database::ensure_record(const std::shared_ptr<const AssetRecord>& record, AssetRecord& out) {
    out = {};
    if (!record) return false;
    const AssetId id = record->id;
    const bool frame = core::on_frame_thread();
    if (frame && !record->imported && !record->in_flight && !record->error.empty()) {
        out.id = id;
        out.path = record->path;
        out.error = record->error;
        return false;
    }
    bool repair = record->missing_intermediates;
    std::string stale;
    if (record->imported && !record->intermediate_files.empty()) {
        {
            const std::lock_guard lock(stood_mutex_);
            if (stood_.contains(id.value)) { out = *record; return true; }
        }
        if (IntermediateFiles{}.complete(*record)) {
            bool watched = false;
            { const std::shared_lock lock(records_mutex_); watched = settings_checked_; }
            if (watched || import_stands(*record)) {
                out = *record;
                const std::shared_lock lock(records_mutex_);
                const std::size_t at = record_of_locked(id);
                if (at != SharedIndex::npos && published_[at] == record) mark_imported(id);
                return true;
            }
            stale = record->intermediate_dir;
        } else {
            const std::unique_lock lock(records_mutex_);
            const std::size_t at = record_of_locked(id);
            if (at == SharedIndex::npos) return false;
            if (published_[at] == record) {
                invalidate_intermediates_locked(at);
                publish_touched_locked();
            } else if (published_[at]->imported) {
                out = *published_[at];
                return true;
            }
            repair = true;
        }
    }

    if (!frame && !repair) return import_single_flight(id, out, stale);
    const bool read_only = only_reads_ || read_only_content();
    if (!frame && !read_only) return import_single_flight(id, out);
    out.id = id;
    out.path = record->path;
    out.missing_intermediates = repair;
    if (read_only) {
        out.error = "cannot import in read-only content";
        if (repair) report_incomplete(out);
        return false;
    }
    {
        const std::lock_guard lock(stood_mutex_);
        if (!record->in_flight && incomplete_reported_.contains(id.value)) {
            out.error = "cannot restore missing intermediates";
            return false;
        }
        out.in_flight = true;
        const auto [it, first] = checking_.try_emplace(id.value);
        if (first) it->second = std::make_shared<detail::ImportWait::Flight>();
        if (auto* wait = detail::ImportWait::current) {
            wait->sources.push_back(it->second);
            if (wait->resume) it->second->readers.push_back(std::move(wait->resume));
        }
        if (!first) return false;
    }
    core::emit(core::Severity::Info, "assets", "waiting for import of " + out.path);
    const auto publish = [this, id](std::string error) {
        std::shared_ptr<detail::ImportWait::Flight> flight;
        {
            const std::lock_guard lock(stood_mutex_);
            auto node = checking_.extract(id.value);
            if (node.empty()) return;
            flight = std::move(node.mapped());
        }
        flight->finish(std::move(error));
    };
    const auto* observer = detail::ImportWait::current;
    const auto lifetime = observer ? observer->lifetime : nullptr;
    if (!read_in_background(this, [this, id, path = out.path, stale = std::move(stale), publish, lifetime] {
            AssetRecord ready;
            const bool ok = import_single_flight(id, ready, stale);
            if (ok) { publish({}); return; }
            std::string error = path + ": " + (ready.error.empty() ? "could not import the source" : ready.error);
            const bool warned = ready.error.empty() && read_only_warned_.load(std::memory_order_acquire);
            if (stale.empty() && !ready.missing_intermediates && !warned) core::emit(core::Severity::Error, "assets", error);
            publish(std::move(error));
        })) {
        publish(out.path + ": cannot start the asset reader");
        out.in_flight = false;
        out.error = "cannot start the asset reader";
        if (repair) report_incomplete(out);
        else core::emit(core::Severity::Error, "assets", out.path + ": " + out.error);
    }
    return false;
}

bool Database::ensure_imported(AssetId id, AssetRecord& out, std::string* subasset_name, AssetRequester requester) {
    return ensure_record(lookup(id, subasset_name, requester), out);
}

bool Database::ensure_imported_path(std::string_view relative, AssetRecord& out) {
    ensure_indexed();
    return ensure_record(relative.empty() ? nullptr : find_path(relative), out);
}

bool Database::idle() const noexcept { return in_flight() == 0 && reads_->pending.load(std::memory_order_acquire) == 0; }
std::size_t Database::in_flight() const noexcept { return in_flight_count_.load(std::memory_order_acquire); }
bool Database::set_issues(std::string_view path, std::string_view tool, std::span<const std::string> reasons) {
    ensure_indexed();
    {
        const std::unique_lock lock(records_mutex_);
        const std::size_t at = record_at_locked(path);
        if (at == SharedIndex::npos) return false;
        AssetRecord& r = edit_record_locked(at);
        const auto own = std::find_if(r.tool_issues.begin(), r.tool_issues.end(), [&](const ToolIssues& t) { return t.tool == tool; });
        if (reasons.empty() && own == r.tool_issues.end()) return true;
        if (own != r.tool_issues.end() && std::ranges::equal(own->reasons, reasons)) return true;
        if (reasons.empty()) r.tool_issues.erase(own);
        else if (own != r.tool_issues.end()) own->reasons.assign(reasons.begin(), reasons.end());
        else r.tool_issues.push_back(ToolIssues{std::string(tool), {reasons.begin(), reasons.end()}});
        const std::string prefix = std::string(tool) + ": ";
        std::erase_if(issues_, [&](const Issue& i) { return i.id == r.id && i.path == r.path && i.reason.starts_with(prefix); });
        for (const std::string& reason : reasons) raise_issue_locked(Issue{r.id, r.path, prefix + reason});
        publish_touched_locked();
    }
    for (bool first = true;; first = false) {
        Published snapshot;
        std::vector<ReplacedId> replaced;
        std::uint64_t generation = 0;
        {
            const std::shared_lock lock(records_mutex_);
            generation = index_generation_;
            snapshot = published_;
            replaced = replaced_;
        }
        if (first) detail::pause_at(detail::g_save_index_pause_fn, detail::g_save_index_pause_user);
        const std::lock_guard wlock(index_write_mutex_);
        if (merged_after_locked(generation)) continue;  // as in save(): the view lacks a record merged since
        return write_index_view_locked(snapshot, replaced, generation, IndexWrite::Wait);
    }
}

std::vector<ChangeEvent> Database::take_events() { std::vector<ChangeEvent> out = std::move(events_); events_.clear(); return out; }

std::uint32_t import_key_version(const Importer& importer, const core::json::Value* settings, std::string_view path) noexcept {
    return importer.key_version != nullptr ? importer.key_version(settings, path) : importer.path_key_version != nullptr ? importer.path_key_version(path) : 0u;
}
core::Sha256 import_key(const Importer& imp, const core::Sha256& content, const core::json::Value& settings, std::string_view path) {
    DerivationKey k;
    k.input("source", content);
    k.input("importer", imp.name);
    k.input("version", static_cast<std::uint64_t>(imp.version));
    k.input("container", kIntermediateMark);
    k.input("settings", core::json::write(settings));
    const std::uint32_t kv = import_key_version(imp, &settings, path);
    if (kv != 0) k.input("key_version", static_cast<std::uint64_t>(kv));
    if (imp.path_in_key || kv != 0) k.input("path", std::string(path));
    return k.finish();
}

namespace {
core::Sha256 base_key_of(const Importer& imp, const core::Sha256& content, const core::json::Value& settings, std::string_view path) { return import_key(imp, content, settings, path); }
// the importer's version or its key_version moved on since the record's import
bool import_outdated(const AssetRecord& r, const Importer& imp, const ManifestEntry* e) noexcept {
    return r.importer_version != imp.version || r.key_version != import_key_version(imp, e != nullptr ? &e->settings : nullptr, r.path);
}
std::vector<std::string> declared_dependencies(const Importer& imp, std::string_view path, const std::vector<std::string>& known) {
    std::vector<std::string> out = known;
    if (imp.dependencies != nullptr) for (std::string& d : imp.dependencies(path)) if (std::find(out.begin(), out.end(), d) == out.end()) out.push_back(std::move(d));
    return out;
}
}  // namespace

bool Database::is_settings_file(std::string_view relative) {
    const std::size_t slash = relative.find_last_of('/');
    const std::string_view name = slash == std::string_view::npos ? relative : relative.substr(slash + 1);
    for (const Importer& i : registry()) if (std::find(i.settings_files.begin(), i.settings_files.end(), name) != i.settings_files.end()) return true;
    return false;
}
namespace {
// assets/.ignore, one pattern a line (# starts a comment), replaces the built-in names; without the file the built-in names apply
std::vector<std::string> ignore_patterns_of(const platform::ResolvedRoot& root) {
    std::string text, full, error;
    std::vector<std::string> out;
    if (!project_file(root, ".ignore", full, error) || !platform::read_text(full, text)) {
        for (const std::string_view n : kDefaultIgnored) out.emplace_back(n);
        return out;
    }
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string_view line(text.data() + at, end - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (!line.empty() && line.front() != '#') out.emplace_back(line);
        at = end + 1;
    }
    return out;
}
}  // namespace
std::vector<std::string> Database::ignore_patterns() const { return ignore_patterns_of(*resolved_); }
namespace {
std::vector<std::string> missing_lines(std::span<const PackageTools> tools, const std::map<const PackageToolFile*, std::size_t>& counts) {
    std::vector<std::string> lines;
    for (const PackageTools& t : tools) {
        if (t.held) continue;
        std::size_t waiting = 0;
        std::string kinds;
        for (const PackageToolFile& f : t.files)
            if (const auto at = counts.find(&f); at != counts.end()) {
                waiting += at->second;
                kinds += (kinds.empty() ? " (" : ", ") + f.name + " " + std::to_string(at->second);
            }
        lines.push_back("module " + t.name + " " + t.version + " is not in this engine: " + (waiting == 0 ? std::string("no file waits") : std::to_string(waiting) + (waiting == 1 ? " file waits" : " files wait")) +
                        " for its tools" + (kinds.empty() ? "" : kinds + ")") + ", and the game plays and builds without them");
    }
    return lines;
}
}  // namespace
std::vector<std::string> missing_tools_lines(std::string_view project) {
    std::vector<GamePackage> packages;
    std::vector<PackageTools> tools;
    std::string error;
    if (!read_packages(project, packages, error, &tools) || std::ranges::all_of(tools, &PackageTools::held)) return {};
    const platform::ResolvedRoot root{std::string(project)};
    const std::vector<std::string> ignore = ignore_patterns_of(root);
    std::vector<std::pair<std::string, platform::FileInfo>> files;
    if (std::string dir; root.inside("assets", dir, error)) list_recursive(root, "assets/", dir, {}, files, &ignore, packages);
    add_files_of(packages, ignore, files);
    std::map<const PackageToolFile*, std::size_t> counts;
    for (const auto& [path, info] : files) if (const ToolFile f = tool_file_of(tools, path)) ++counts[f.kind];
    return missing_lines(tools, counts);
}
std::vector<std::string> missing_tools_lines(const Database& database) {
    const Database::Contents now = database.contents();
    if (std::ranges::all_of(*now.tools, &PackageTools::held)) return {};
    std::map<const PackageToolFile*, std::size_t> counts;
    for (const std::shared_ptr<const AssetRecord>& r : now.records) if (const ToolFile f = tool_file_of(*now.tools, r->path)) ++counts[f.kind];
    return missing_lines(*now.tools, counts);
}
void Database::note_settings(std::string_view relative) {
    if (!is_settings_file(relative) || settings_state_.get()->contains(relative)) return;
    SettingsStamp st;
    const std::string full = checked_file(relative);
    platform::FileInfo fi;
    std::vector<std::uint8_t> bytes;
    if (platform::stat(full, fi) && platform::read_file(full, bytes)) {
        st.present = true;
        st.size = fi.size;
        st.modified_ns = fi.modified_ns;
        st.changed_ns = fi.changed_ns;
        st.hash = core::sha256(bytes);
    }
    settings_state_.own().emplace(std::string(relative), st);
}
// whether the record's import ran under the manifest's settings now; a record from an index without them is asked its key
Database::Under Database::under_settings(const platform::ResolvedRoot& project, const AssetRecord& r, const ManifestEntry* e) {
    if (r.import_settings_known) return r.import_settings == core::json::write(e != nullptr ? e->settings : core::json::Value()) ? Under::Same : Under::Other;
    const Importer* imp = importer_for(r.path);
    if (imp == nullptr || r.intermediate_dir.empty()) return Under::Learnt;
    // the folder was keyed over the dependencies known before that import: none at a first import, the recorded ones after
    const core::Sha256 base = base_key_of(*imp, r.content_hash, e != nullptr ? e->settings : core::json::Value(), r.path);
    const auto sits_in = [&](const std::vector<std::string>& dependencies) { return r.intermediate_dir.ends_with(intermediate_key(base, project, declared_dependencies(*imp, r.path, dependencies)).hex()); };
    return sits_in(r.dependencies) || sits_in({}) ? Under::Learnt : Under::Other;
}
bool Database::imported_under_settings(AssetRecord& r, const ManifestEntry* e) const {
    const Under under = under_settings(project(), r, e);
    if (under != Under::Learnt) return under == Under::Same;
    r.import_settings = core::json::write(e != nullptr ? e->settings : core::json::Value());
    r.import_settings_known = true;
    return true;
}
// the derivation this record sits in is not the one its settings files give now: they changed while no editor watched
bool Database::settings_moved(const platform::ResolvedRoot& project, const AssetRecord& r, const ManifestEntry* e, std::map<std::string, std::optional<core::Sha256>>& known) {
    const Importer* imp = importer_for(r.path);
    if (imp == nullptr || (imp->dependencies == nullptr && (!r.imported || r.dependencies.empty())) || r.intermediate_dir.empty()) return false;
    const core::Sha256 base = base_key_of(*imp, r.content_hash, e != nullptr ? e->settings : core::json::Value(), r.path);
    const auto sits_in = [&](const std::vector<std::string>& dependencies) {
        DependencySnapshot snapshot;
        for (const std::string& d : fold_dependencies(declared_dependencies(*imp, r.path, dependencies))) {
            if (!known.contains(d)) known.merge(snapshot_dependencies(project, std::span<const std::string>(&d, 1)));
            snapshot.emplace(d, known.at(d));
        }
        return r.intermediate_dir.ends_with(intermediate_key(base, snapshot).hex());
    };
    return !sits_in(r.dependencies) && !sits_in({});
}

bool Database::import_stands(const AssetRecord& r) {
    if (only_reads_ || r.intermediate_dir.empty() || read_only_content()) return true;
    const Importer* imp = importer_for(r.path);
    if (imp == nullptr || !imp->fn) return true;
    const core::LoadWait held("comparing an import with the files it read", r.path);
    const auto read = [&](const std::string& path) {
        sources_read_.fetch_add(1, std::memory_order_acq_rel);
        sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
        DependencySnapshot one = snapshot_dependencies(project(), std::span<const std::string>(&path, 1));
        return one.empty() ? std::optional<core::Sha256>() : one.begin()->second;
    };
    // a listed file's hash as it is now: its record's where the stamp proves it, nothing when it is gone
    bool moved = false;
    const auto hash_now = [&](const AssetRecord& file) {
        core::Sha256 hash;
        bool was_read = false;
        const SourceMatch match = source_current(file, nullptr, &hash, &was_read);
        if (match == SourceMatch::Same) return std::optional(file.content_hash);
        const std::optional<core::Sha256> now = match == SourceMatch::Missing ? std::nullopt : was_read ? std::optional(hash) : read(file.path);
        moved = moved || !now || *now != file.content_hash;
        return now;
    };
    const bool stands = [&] {
        const std::optional<core::Sha256> source = hash_now(r);
        if (!source) return true;  // nothing is there to import again
        core::json::Value settings;
        {
            const std::shared_lock lock(records_mutex_);
            if (const ManifestEntry* e = std::as_const(manifest_).find(r.id)) settings = e->settings;
        }
        DependencySnapshot now;
        for (const std::string& d : fold_dependencies(declared_dependencies(*imp, r.path, r.dependencies))) {
            std::shared_ptr<const AssetRecord> listed;
            {
                const std::shared_lock lock(records_mutex_);
                if (const std::size_t at = record_at_locked(d); at != SharedIndex::npos) listed = published_[at];
            }
            now.emplace(d, listed != nullptr ? hash_now(*listed) : read(d));
        }
        const core::Sha256 base = base_key_of(*imp, *source, settings, r.path);
        if (r.intermediate_dir.ends_with(intermediate_key(base, now).hex())) return true;
        // an older index: a first import's folder was named without the files it read
        if (moved) return false;
        DependencySnapshot declared;
        for (const std::string& d : fold_dependencies(declared_dependencies(*imp, r.path, {}))) if (const auto it = now.find(d); it != now.end()) declared.insert(*it);
        return r.intermediate_dir.ends_with(intermediate_key(base, declared).hex());
    }();
    return stands;
}

// The hashes of files an import reads, from what the database knows: a source's record, a settings file's state, `met` before both.
std::map<std::string, std::optional<core::Sha256>> Database::known_hashes_locked(const std::vector<std::string>& files, const std::map<std::string, std::optional<core::Sha256>>& met) const {
    DependencySnapshot out;
    const SettingsState& settings = *settings_state_.get();
    for (const std::string& f : files) {
        if (const auto it = met.find(f); it != met.end()) { out.emplace(f, it->second); continue; }
        if (const std::size_t at = record_at_locked(f); at != SharedIndex::npos && !(records_[at].content_hash == core::Sha256{})) { out.emplace(f, records_[at].content_hash); continue; }
        if (const auto it = settings.find(f); it != settings.end()) { out.emplace(f, it->second.present ? std::optional(it->second.hash) : std::nullopt); continue; }
        // as the last walk read it: the import's job compares and says when it is another by then
        if (const auto it = others_.find(f); it != others_.end()) { out.emplace(f, it->second); continue; }
        const core::LoadWait held("hashing a file an import reads that is no source of the project", f);
        out.merge(snapshot_dependencies(project(), std::span<const std::string>(&f, 1)));
    }
    return out;
}

void Database::raise_issue_locked(Issue issue) {
    issue_ids_.insert(issue.id.value);
    issues_.push_back(std::move(issue));
}
void Database::note_issues_locked(const AssetRecord& r, bool warnings, bool tools) {
    const std::size_t before = issues_.size();
    if (warnings) push_warnings(issues_, r);
    if (tools) push_tool_issues(issues_, r);
    if (issues_.size() != before) issue_ids_.insert(r.id.value);
}
void Database::clear_issues_locked(AssetId id) {
    if (issue_ids_.erase(id.value) != 0) std::erase_if(issues_, [&](const Issue& i) { return i.id == id; });
}

void Database::queue_import(std::size_t at, const ImportCall& call) {
    AssetRecord& r = edit_record_locked(at);
    const Importer* imp = importer_for(r.path);
    // what this import runs under, also when it fails before it runs: the next change of the settings is a new one
    const ManifestEntry* entry = std::as_const(manifest_).find(r.id);
    core::json::Value settings = entry != nullptr ? entry->settings : core::json::Value();
    r.import_settings = core::json::write(settings);
    r.import_settings_known = true;
    r.in_flight = false;
    r.imported = false;
    r.error.clear();
    clear_issues_locked(r.id);
    note_issues_locked(r, false);
    const auto fails = [&](std::string why) {
        r.error = std::move(why);
        if (r.missing_intermediates) report_incomplete(r);
        raise_issue_locked(Issue{r.id, r.path, r.error});
        events_.push_back(ChangeEvent{ChangeEvent::Failed, r.id, r.path});
    };
    if (r.missing_intermediates && read_only_content()) { fails("cannot restore missing intermediates in read-only content"); return; }
    const std::string licence = call.licence != nullptr ? *call.licence : licence_for_with_default(r.path, manifest_.default_licence());
    if (licence.empty()) { fails("no licence: add assets/<folder>/.licence or a default licence to the manifest"); return; }
    if (entry != nullptr && entry->licence.empty()) { manifest_.find(r.id)->licence = licence; manifest_touched_ = true; }
    if (imp == nullptr) {
        r.kind = Kind::Unknown;
        fails(std::string(kNoImporter));
        return;
    }
    const bool async = jobs::started();
    auto p = std::make_unique<Pending>();
    p->id = r.id;
    p->relative = p->record = r.path;
    p->importer = imp;
    if (call.bytes != nullptr) {
        p->bytes = std::move(*call.bytes);  // the bytes the pass hashed into r.content_hash
    } else if (async) {
        p->reads = true;  // beside the frame: the job reads it and says when it is not what the pass recorded
    } else {
        std::string full, refused;
        if (!file(r.path, full, refused) || !platform::read_file(full, p->bytes)) { fails(refused.empty() ? std::string(kUnread) : refused); return; }
        sources_read_.fetch_add(1, std::memory_order_acq_rel);
        const core::Sha256 read_hash = core::sha256(p->bytes);
        sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
        // the import is keyed by what it reads; a change met here is marked, so the next pass raises it and imports the dependents
        if (!(read_hash == r.content_hash)) {
            r.content_hash = read_hash;
            r.modified_ns = -1;
            r.stamp_settled = false;
            note_checked_locked(r.id, false);
        }
    }
    p->settings = std::move(settings);
    p->input.id = r.id;
    p->input.relative = r.path;
    p->input.content_hash = r.content_hash;
    p->input.settings = &p->settings;
    // the intermediate directory is content-addressed: source hash plus importer version, and the settings files the importer names for this path
    p->base_key = base_key_of(*imp, r.content_hash, p->settings, r.path);
    p->known_deps = declared_dependencies(*imp, r.path, r.dependencies);
    p->known_folded = fold_dependencies(p->known_deps);
    p->attempt = call.attempt;
    p->licence = licence;
    for (const std::string& d : p->known_deps) note_settings(d);
    p->cache = derivations_ == nullptr || derivations_->server_url().empty() ? nullptr : derivations_.get();
    p->project = resolved_;
    p->pre = known_hashes_locked(p->known_folded, call.met != nullptr ? *call.met : DependencySnapshot{});
    // the previous import's dependencies enter the key by content
    const std::string hex = intermediate_key(p->base_key, p->pre).hex();
    p->queued_dir = intermediate_dir_of(cache_dir(), hex);
    p->actual_dir = p->queued_dir;
    {
        const std::lock_guard ilock(inflight_mutex_);
        if (const auto it = inflight_.find(r.id.value); it != inflight_.end()) {
            // an import of the same bytes for another record of this id, one that went or one beside it, brings this one nothing
            const bool own = std::ranges::any_of(pending_, [&](const std::unique_ptr<Pending>& q) { return q->done == it->second->counter && q->record == r.path; });
            if (!it->second->from_poll || (own && it->second->intermediate_dir == p->queued_dir)) {
                r.in_flight = it->second->from_poll;
                return;
            }
        }
        auto held = std::make_unique<InFlight>();
        held->from_poll = true;
        held->counter = p->done;
        held->intermediate_dir = p->queued_dir;
        inflight_[r.id.value] = std::move(held);
    }
    r.intermediate_dir = p->queued_dir;
    p->previous_version = r.rebases_from.value_or(r.importer_version);
    r.importer_version = imp->version;
    r.key_version = import_key_version(*imp, &p->settings, r.path);
    r.in_flight = true;
    p->held = p->bytes.size();
    queued_bytes_.fetch_add(p->held, std::memory_order_acq_rel);
    Pending* raw = p.get();
    pending_.push_back(std::move(p));
    count_in_flight_locked();
    if (async) { ++imports_queued_; report_imports(); }
    auto run = [this, raw] {
        JAGE_PROFILE_ZONE("import", "assets");
        if (dropping_.load(std::memory_order_acquire)) return;
        {
            const std::lock_guard ilock(inflight_mutex_);
            if (const auto fi = inflight_.find(raw->id.value); fi != inflight_.end() && fi->second->from_poll && fi->second->counter == raw->done) {
                fi->second->owner = std::this_thread::get_id();
            }
        }
        const core::LoadWait importing("the import of a scanned asset", raw->relative);
        if (const auto pause = detail::import_pause.load()) pause(raw->relative);
        StageDir stage{make_stage_dir(cache_dir())};
        raw->input.intermediate_dir = stage.path;
        std::string refused;
        const bool inside = project_file(*raw->project, raw->relative, raw->input.path, refused);
        if (!inside) raw->input.path.clear();
        const bool have = !raw->reads || (inside && platform::read_file(raw->input.path, raw->bytes));
        raw->input.bytes = raw->bytes;
        if (raw->reads && have) {
            sources_read_.fetch_add(1, std::memory_order_acq_rel);
            const core::Sha256 hash = core::sha256(raw->bytes);
            sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
            if (!(hash == raw->input.content_hash)) raw->moved = hash;
        }
        if (!have) {
            raw->output = ImportOutput{};
            raw->output.error = refused.empty() ? std::string(kUnread) : refused;
        } else if (raw->moved) {
            raw->output = ImportOutput{};  // the pass keys it again by the bytes read here
        } else if (!platform::create_directories(stage.path)) {
            const std::string reason = platform::write_failure(stage.path);
            raw->output = ImportOutput{};
            raw->output.error = "cannot create staging directory: " + reason;
        } else {
            core::Sha256 restored_key;
            // a warm server hands over a first machine's import; a changed dependency is a miss
            const bool restored = raw->cache != nullptr && fetch_intermediate(*raw->cache, raw->base_key, raw->known_folded, raw->pre, *raw->project, stage.path, raw->output, restored_key);
            if (restored) {
                const std::string actual_dir = intermediate_dir_of(cache_dir(), restored_key.hex());
                if (install_staged_files(stage.path, actual_dir, raw->output.files, raw->output.error)) {
                    raw->actual_dir = actual_dir;
                    raw->resolved_deps = fold_dependencies(raw->output.dependencies);
                    raw->restored.store(true, std::memory_order_relaxed);
                }
            } else {
                raw->output = ImportOutput{};
                if (raw->importer->fn) raw->importer->fn(raw->input, raw->output);
                else raw->output.error = "importer " + raw->importer->name + " has no import function";
                if (raw->output.error.empty()) {
                    DependencySnapshot resolved;
                    std::vector<std::string> folded_deps;
                    std::string reason;
                    const VerifyStatus vs = resolve_output_dependencies(raw->pre, *raw->project, raw->output, resolved, folded_deps, reason);
                    if (vs == VerifyStatus::Ok) {
                        const core::Sha256 actual_key = intermediate_key(raw->base_key, resolved);
                        const std::string actual_dir = intermediate_dir_of(cache_dir(), actual_key.hex());
                        std::vector<std::uint8_t> blob;
                        const bool packed = raw->cache != nullptr && pack_intermediate_with_hashes(resolved, stage.path, raw->output, blob);
                        if (install_staged_files(stage.path, actual_dir, raw->output.files, raw->output.error)) {
                            raw->actual_dir = actual_dir;
                            raw->resolved_deps = std::move(folded_deps);
                            if (raw->cache != nullptr && packed) publish_intermediate_blob(*raw->cache, raw->base_key, raw->known_folded, resolved, blob);
                        }
                    } else if (vs == VerifyStatus::Retryable) {
                        core::emit(core::Severity::Info, "assets", raw->relative + ": dependency verification retryable (" + reason + "): not published");
                        if (raw->attempt == 0) {
                            raw->met = snapshot_dependencies(*raw->project, folded_deps);
                            raw->retry_deps = std::move(folded_deps);
                            raw->needs_reimport = true;
                        } else {
                            raw->output.error = "dependency changed during import: " + reason;
                        }
                    } else {
                        core::emit(core::Severity::Info, "assets", raw->relative + ": dependency verification refused (" + reason + "): not published");
                        raw->output.error = "dependency verification failed: " + reason;
                    }
                }
            }
        }
        if (!raw->moved) {
            raw->input.bytes = {};
            raw->bytes = {};
            queued_bytes_.fetch_sub(std::exchange(raw->held, 0), std::memory_order_acq_rel);
        }
        imports_ended_.fetch_add(1, std::memory_order_acq_rel);
        raw->finished.store(true, std::memory_order_release);
        {
            const std::lock_guard ilock(inflight_mutex_);
            if (const auto fi = inflight_.find(raw->id.value); fi != inflight_.end() && fi->second->from_poll && fi->second->counter == raw->done) {
                fi->second->owner = std::thread::id{};
            }
            inflight_cv_.notify_all();
        }
    };
    if (async) jobs::run(jobs::JobDesc{"import", "assets", run, raw->done.get()});
    else run();
}

void Database::count_in_flight_locked() {
    imports_queued_now_.store(pending_.size(), std::memory_order_release);
    in_flight_count_.store(pending_.size() + rebases_.size() + (rebase_run_ != nullptr ? rebase_run_->models.size() : 0), std::memory_order_release);
}

void Database::report_imports() {
    const std::size_t left = sources_left_.load(std::memory_order_acquire);
    if (pending_.empty()) imports_queued_ = 0;
    if (imports_queued_ == 0 && left == 0) { import_work_.reset(); return; }
    if (import_work_ == nullptr) import_work_ = std::make_unique<core::Work>("Import assets");
    std::string step = pending_.empty() ? std::string() : std::string(platform::file_name(pending_.front()->relative));
    if (left != 0) step += (step.empty() ? "" : ", ") + std::to_string(left) + (left == 1 ? " source" : " sources") + " not read yet";
    import_work_->step(step, imports_queued_ - std::min<std::uint64_t>(pending_.size(), imports_queued_), imports_queued_);
}

bool Database::apply_finished(std::int64_t until, bool whole_sets) {
    if (dropping_.load(std::memory_order_acquire)) return false;
    bool changed = false, late = false;
    struct Again { AssetId id; std::uint8_t attempt = 0; std::optional<std::vector<std::uint8_t>> bytes; DependencySnapshot met; std::string licence; };
    std::vector<Again> import_again;
    const auto apply = [&](Pending& p) {
        if (!p.needs_reimport && !p.moved) (p.restored.load(std::memory_order_relaxed) ? imports_restored_ : imports_run_).fetch_add(1, std::memory_order_release);
        // a later import of the record supersedes one queued before: its source or settings moved on while it ran
        const std::size_t at = id_index_.find(p.id.value, [&](std::size_t i) { return records_[i].id == p.id && records_[i].path == p.record && records_[i].in_flight && records_[i].intermediate_dir == p.queued_dir; });
        if (at == SharedIndex::npos) return;
        changed = true;
        ++pass_events_;
        AssetRecord& r = edit_record_locked(at);
        r.in_flight = false;
        // the source changed after the pass that recorded it: keyed again by the bytes read here, and marked, so the next pass raises the change
        if (p.moved) {
            r.importer_version = p.previous_version;
            r.content_hash = *p.moved;
            r.modified_ns = -1;
            r.stamp_settled = false;
            note_checked_locked(r.id, false);
            import_again.push_back({r.id, p.attempt, std::move(p.bytes), {}, p.licence});
            return;
        }
        if (p.needs_reimport) {
            r.importer_version = p.previous_version;
            if (!p.retry_deps.empty()) r.dependencies = std::move(p.retry_deps);
            import_again.push_back({r.id, static_cast<std::uint8_t>(p.attempt + 1), std::nullopt, std::move(p.met), p.licence});
            return;
        }
        r.kind = p.output.kind == Kind::Other ? p.importer->kind : p.output.kind;
        r.intermediate_files = std::move(p.output.files);
        r.dependencies = p.output.error.empty() ? std::move(p.resolved_deps) : fold_dependencies(p.output.dependencies);
        r.metadata = std::move(p.output.metadata);
        ++applied_serial_;
        for (const std::string& d : r.dependencies) fresh_readers_.emplace(d, Reader{applied_serial_, r.id});
        const ManifestEntry* e = std::as_const(manifest_).find(r.id);
        const ManifestEntry* listed = e != nullptr && e->path == r.path ? e : nullptr;  // never another source's entry
        const std::string settings = core::json::write(e != nullptr ? e->settings : core::json::Value());
        const std::vector<SubAsset> before = listed != nullptr && !listed->subassets.empty() ? listed->subassets : r.subassets;
        r.subassets = subassets_named(r.id, p.output.subassets);
        if (listed != nullptr) {
            ManifestEntry now = *listed;
            now.subassets = r.subassets;
            if (p.output.error.empty()) keep_aliases(now, before, p.output.renamed);
            const auto same_alias = [](const SubAssetAlias& a, const SubAssetAlias& b) { return a.name == b.name && a.id == b.id && a.of == b.of; };
            if (!same_subassets(now.subassets, listed->subassets) || !std::ranges::equal(now.aliases, listed->aliases, same_alias)) { *manifest_.find(r.id) = std::move(now); manifest_touched_ = true; }
        }
        if (p.output.error.empty()) {
            r.intermediate_dir = p.actual_dir;
            r.imported = true;
            if (std::exchange(r.missing_intermediates, false)) imports_repaired_.fetch_add(1, std::memory_order_release);
            mark_imported(r.id);
            r.error.clear();
            note_issues_locked(r, true, false);  // the tools' stand since it was queued
            events_.push_back(ChangeEvent{ChangeEvent::Imported, r.id, r.path});
            ask_rebase_locked(at, p.previous_version);
        } else {
            r.imported = false;
            r.error = p.output.error;
            if (r.missing_intermediates) report_incomplete(r);
            raise_issue_locked(Issue{r.id, r.path, r.error});
            events_.push_back(ChangeEvent{ChangeEvent::Failed, r.id, r.path});
        }
        // the entry's settings changed while this import ran: the scan that skipped it in flight imports it again; so did a source it read
        if (r.import_settings != settings) import_again.push_back({r.id, 0, std::nullopt, {}, p.licence});
        if (touched_in_flight_.erase(r.id.value) != 0) import_again.push_back({r.id, 0, std::nullopt, {}, p.licence});
    };
    // a job that has ended may still touch its counter
    const auto ended = [](const Pending& p) { return p.finished.load(std::memory_order_acquire) && p.done->done(); };
    const auto runs_again = [&](const Pending& p) { return p.moved || p.needs_reimport || touched_in_flight_.contains(p.id.value); };
    const auto group_of = [&](AssetId id) { const auto at = together_.find(id.value); return at != together_.end() ? at->second : 0; };
    std::set<std::uint64_t> open, begun, left;  // groups of together_: with an import to come, taken over now, still waited for
    if (whole_sets && !together_.empty()) {
        for (const AssetId id : due_order_) if (const std::uint64_t g = group_of(id); g != 0) open.insert(g);
        for (const auto& p : pending_) if (const std::uint64_t g = group_of(p->id); g != 0 && (!ended(*p) || runs_again(*p))) open.insert(g);
        left = open;
    }
    std::vector<std::unique_ptr<Pending>> waits;
    waits.reserve(pending_.size());
    for (std::unique_ptr<Pending>& next : pending_) {
        Pending& p = *next;
        const std::uint64_t group = whole_sets ? group_of(p.id) : 0;
        const bool waits_for_set = open.contains(group) && !runs_again(p);
        if ((late && !begun.contains(group)) || waits_for_set || !ended(p)) {
            if (group != 0) left.insert(group);
            waits.push_back(std::move(next));
            continue;
        }
        if (group != 0 && !open.contains(group)) begun.insert(group);
        apply(p);
        queued_bytes_.fetch_sub(p.held, std::memory_order_acq_rel);
        imports_ended_.fetch_sub(1, std::memory_order_acq_rel);
        {
            const std::lock_guard ilock(inflight_mutex_);
            if (const auto fi = inflight_.find(p.id.value); fi != inflight_.end() && fi->second->from_poll && fi->second->counter == p.done) inflight_.erase(fi);
            inflight_cv_.notify_all();
        }
        late = over(until);
    }
    pending_ = std::move(waits);
    if (whole_sets) std::erase_if(together_, [&](const auto& of) { return !left.contains(of.second); });
    for (Again& again : import_again) {
        const std::size_t at = record_of_locked(again.id);
        if (at == SharedIndex::npos || records_[at].in_flight) continue;
        if (manifest_waits_) { ask_import_locked(again.id, true, &again.licence); continue; }
        queue_import(at, ImportCall{again.bytes ? &*again.bytes : nullptr, again.attempt, &again.met, &again.licence});
    }
    count_in_flight_locked();
    report_imports();
    return changed;
}

void Database::ask_rebase_locked(std::size_t at, std::uint32_t previous) {
    const AssetRecord& r = records_[at];
    const core::json::Value* roots = r.metadata.find("rebased");
    if (r.kind != Kind::Model || previous >= kModelRebaseVersion || roots == nullptr || roots->type() != core::json::Type::Object) return;
    Rebase next{r.id, r.path, *roots, {}, previous};
    for (const SubAsset& sub : r.subassets) next.ids.push_back(sub.id.str());
    rebases_.push_back(std::move(next));
    edit_record_locked(at).rebases_from = previous;
}

// Once for all models that wait, so not before the imports have ended: the look reads every scene and prefab.
bool Database::rebase_due_locked() const {
    return !rebases_.empty() && pending_.empty() && due_.empty() && under_way_ == nullptr && sources_left_.load(std::memory_order_acquire) == 0;
}

bool Database::step_rebase_locked(std::int64_t until) {
    if (rebase_run_ == nullptr) {
        // the pass that takes a walk's last item has it under way still
        if (rebases_.empty() || !pending_.empty() || !due_.empty() || (under_way_ != nullptr && !under_way_->left.empty())) return true;
        rebase_run_ = std::make_shared<RebaseRun>();
        rebase_run_->models = std::exchange(rebases_, {});
        publish_touched_locked();
        rebase_run_->records = published_;
        const auto look = [this, run = rebase_run_, project = resolved_] {
            run->look(*project, dropping_);
            run->ended.store(true, std::memory_order_release);
        };
        if (jobs::started()) {
            jobs::JobDesc job{"rebase-placed-copies", "assets", look, &rebase_run_->done};
            job.background = true;
            jobs::run(std::move(job));
        } else {
            look();
        }
    }
    if (!rebase_run_->ended.load(std::memory_order_acquire) || !rebase_run_->done.done()) return true;
    if (!rebase_run_->write(project(), until)) return false;
    end_rebase_locked(*rebase_run_);
    rebase_run_.reset();
    count_in_flight_locked();
    return true;
}

void Database::end_rebase_locked(RebaseRun& run) {
    for (Rebase& m : run.models) {
        const std::size_t at = record_of_locked(m.id);
        if (at == SharedIndex::npos) continue;
        events_.push_back(ChangeEvent{ChangeEvent::Rebased, m.id, records_[at].path, std::exchange(m.rewrites, {})});
        if (std::exchange(m.stale, false)) { rebases_.push_back(std::move(m)); continue; }
        if (!records_[at].in_flight) edit_record_locked(at).rebases_from.reset();
    }
}

bool Database::import_record_unlocked(AssetRecord& r, const core::json::Value& settings, const std::string& licence, bool& restored) {
    restored = false;
    if (r.imported && !r.intermediate_files.empty()) return true;
    if (only_reads_ || !platform::read_only_root(root_).empty()) return false;
    const Importer* imp = importer_for(r.path);
    if (imp == nullptr || !imp->fn) return false;
    if (licence.empty()) return false;
    const std::string full = checked_file(r.path);
    platform::FileInfo fi;
    std::vector<std::uint8_t> bytes;
    const core::LoadWait held("the import of an asset", r.path);
    if (full.empty() || !platform::stat(full, fi) || !platform::read_file(full, bytes)) return false;
    sources_read_.fetch_add(1, std::memory_order_acq_rel);
    const core::Sha256 hash = core::sha256(bytes);
    sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
    const core::Sha256 base = base_key_of(*imp, hash, settings, r.path);
    std::vector<std::string> deps = declared_dependencies(*imp, r.path, r.dependencies);
    DerivationCache* cache = derivations_ == nullptr || derivations_->server_url().empty() ? nullptr : derivations_.get();
    std::string final_dir;
    std::vector<std::string> final_deps;
    ImportOutput output;
    for (std::uint8_t attempt = 0; attempt < 2; ++attempt) {
        const std::vector<std::string> known_folded = fold_dependencies(deps);
        const DependencySnapshot pre = snapshot_dependencies(project(), known_folded);
        StageDir stage{make_stage_dir(cache_dir())};
        if (!platform::create_directories(stage.path)) {
            if (r.missing_intermediates) {
                r.error = "cache directory is not writable (" + cache_dir() + ")";
            } else if (!read_only_warned_.exchange(true, std::memory_order_acq_rel)) {
                core::emit(core::Severity::Warning, "assets", "asset " + r.id.str() + ": cache directory is not writable (" + cache_dir() + ")");
            }
            return false;
        }
        ImportInput input;
        input.id = r.id;
        input.path = full;
        input.relative = r.path;
        input.content_hash = hash;
        input.bytes = bytes;
        input.settings = &settings;
        input.intermediate_dir = stage.path;
        output = ImportOutput{};
        core::Sha256 restored_key;
        restored = cache != nullptr && fetch_intermediate(*cache, base, known_folded, pre, project(), stage.path, output, restored_key);
        if (restored) {
            final_dir = intermediate_dir_of(cache_dir(), restored_key.hex());
            if (!install_staged_files(stage.path, final_dir, output.files, output.error)) { r.error = output.error; return false; }
            final_deps = fold_dependencies(output.dependencies);
            break;
        }
        imp->fn(input, output);
        if (!output.error.empty()) { r.error = output.error; return false; }
        DependencySnapshot resolved;
        std::vector<std::string> folded_deps;
        std::string reason;
        const VerifyStatus vs = resolve_output_dependencies(pre, project(), output, resolved, folded_deps, reason);
        if (vs == VerifyStatus::Ok) {
            const core::Sha256 actual_key = intermediate_key(base, resolved);
            final_dir = intermediate_dir_of(cache_dir(), actual_key.hex());
            std::vector<std::uint8_t> blob;
            const bool packed = cache != nullptr && pack_intermediate_with_hashes(resolved, stage.path, output, blob);
            if (!install_staged_files(stage.path, final_dir, output.files, output.error)) { r.error = output.error; return false; }
            if (cache != nullptr && packed) publish_intermediate_blob(*cache, base, known_folded, resolved, blob);
            final_deps = std::move(folded_deps);
            break;
        }
        if (vs == VerifyStatus::Retryable && attempt == 0) {
            core::emit(core::Severity::Info, "assets", r.path + ": dependency verification retryable (" + reason + "): not published");
            deps = declared_dependencies(*imp, r.path, folded_deps);
            continue;
        }
        core::emit(core::Severity::Info, "assets", r.path + ": dependency verification refused (" + reason + "): not published");
        r.error = (vs == VerifyStatus::Retryable ? "dependency changed during import: " : "dependency verification failed: ") + reason;
        return false;
    }
    r.content_hash = hash;
    r.size = fi.size;
    r.modified_ns = fi.modified_ns;
    r.changed_ns = fi.changed_ns;
    r.stamp_settled = false;
    r.importer_version = imp->version;
    r.key_version = import_key_version(*imp, &settings, r.path);
    r.import_settings = core::json::write(settings);
    r.import_settings_known = true;
    r.kind = output.kind == Kind::Other ? imp->kind : output.kind;
    r.intermediate_dir = final_dir;
    r.intermediate_files = std::move(output.files);
    r.dependencies = std::move(final_deps);
    r.metadata = std::move(output.metadata);
    r.imported = true;
    r.error.clear();
    if (!output.subassets.empty()) {
        r.subassets = subassets_named(r.id, output.subassets);
    }
    return !r.intermediate_files.empty();
}

std::size_t Database::poll(bool write) {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    return pass_locked(ScanMode::Stamps, write);
}

bool Database::take_index_due() {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    if (!poll_save_due_ || !settled_since_load_ || !unsure_left_ || unsure_left_->count != 0) return false;
    poll_save_due_ = false;
    return true;
}

void Database::index_unwritten() {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    poll_save_due_ = true;
}

std::vector<GamePackage> Database::bare_packages() const {
    std::vector<GamePackage> mounted;
    const std::lock_guard lock(packages_mutex_);
    for (const GamePackage& p : packages_) { GamePackage bare; bare.name = p.name; bare.prefix = p.prefix; mounted.push_back(std::move(bare)); }
    return mounted;
}

struct Database::View {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string folder, cache;
    Published records;
    SharedIndex by_path, checked;
    std::shared_ptr<const Manifest> manifest;
    SharedBlock<SettingsState> settings;
    std::shared_ptr<const std::vector<std::string>> folders;
    std::shared_ptr<Walk> spent;
    std::shared_ptr<SetWrites> set_writes;  // null: no set waits
    std::string read_from;
    core::Sha256 packages_seen;
    ClockSeam clocks;
    std::uint64_t pass = 0, serial = 0, settings_asked = 0, verify_budget = 0, held_bytes = 0;
    std::size_t held = 0;
    bool refuse = false, read_only = false, packages = false, compare = false, first_look = false, reconcile = false;
};

Database::View Database::view_locked() const {
    View v;
    v.root = resolved_;
    v.folder = root_;
    v.cache = cache_dir();
    v.records = published_;
    v.by_path = path_index_;
    v.checked = checked_;
    v.manifest = std::make_shared<const Manifest>(manifest_);
    v.settings = settings_state_;
    v.folders = folders_;
    v.read_from = read_from_;
    v.packages_seen = packages_seen_;
    if (const ClockSeam* s = seam_.load(std::memory_order_acquire); s != nullptr) v.clocks = *s;
    if (waits_for_sets_.load(std::memory_order_acquire)) v.set_writes = set_writes_;
    v.pass = pass_.load(std::memory_order_acquire);
    v.serial = applied_serial_;
    v.settings_asked = settings_asked_;
    v.verify_budget = poll_verify_budget_;
    v.held_bytes = queued_bytes_.load(std::memory_order_acquire);
    v.held = pending_.size();
    v.refuse = listing_.load(std::memory_order_acquire) == Listing::Refuse;
    v.read_only = !platform::read_only_root(root_).empty();
    v.packages = package_mounts_ != nullptr;
    v.compare = settings_compared_ != settings_asked_;
    v.first_look = !settings_checked_;
    v.reconcile = reconcile_due_;
    if (!v.read_only) probed_.store(true, std::memory_order_release);  // the look may write the probe file of this process
    return v;
}

namespace {
std::uint64_t first_bytes(const core::Sha256& hash) noexcept {
    std::uint64_t out = 0;
    std::memcpy(&out, hash.bytes.data(), sizeof out);
    return out;
}

std::string checked_path(const platform::ResolvedRoot& root, std::string_view relative) {
    std::string full, error;
    return project_file(root, relative, full, error) ? full : std::string();
}

const std::pair<std::string, platform::FileInfo>* listed_file(const std::vector<std::pair<std::string, platform::FileInfo>>& files, std::string_view path) {
    const auto at = std::ranges::lower_bound(files, path, {}, [](const auto& f) { return std::string_view(f.first); });
    return at != files.end() && at->first == path ? &*at : nullptr;
}
}  // namespace

// `path` is one of the named files or folders, or lies below one.
static bool names(const std::vector<std::string>& only, std::string_view path) noexcept {
    return std::ranges::any_of(only, [&](const std::string& o) { return path == o || (path.size() > o.size() && path.starts_with(o) && path[o.size()] == '/'); });
}

Database::Walk Database::walk_of(std::vector<std::string> paths) const {
    JAGE_PROFILE_ZONE("walk.named", "assets");
    const std::vector<GamePackage> mounted = bare_packages();
    std::erase_if(paths, [&](const std::string& p) { return p.empty() || p.front() == '.' || p.find("/.") != std::string::npos || package_for(mounted, p + "/") != nullptr; });
    View view;
    { const std::unique_lock lock(records_mutex_); view = view_locked(); }
    Walk w;
    w.named = true;
    w.only = std::move(paths);
    list_named(*view.root, mounted, w);
    look(view, WalkShare{}, ScanMode::Unsure, w);
    return w;
}

// What the named files and folders are now, with the folders above them.
void Database::list_named(const platform::ResolvedRoot& root, const std::vector<GamePackage>& mounted, Walk& w) {
    const std::vector<std::string> ignore = ignore_patterns_of(root);
    std::set<std::string> folders, gone;
    for (const std::string& path : w.only) {
        std::string full, refused;
        platform::FileInfo info;
        for (std::size_t cut = path.rfind('/'); cut != std::string::npos && cut != 0; cut = path.rfind('/', cut - 1)) {
            const std::string parent = path.substr(0, cut);
            (root.inside("assets/" + parent, full, refused) && platform::is_directory(full) ? folders : gone).insert(parent);
        }
        if (ignored(&ignore, path) || !root.inside("assets/" + path, full, refused) || !platform::stat(full, info)) continue;
        if (!info.directory) { w.files.emplace_back(path, std::move(info)); continue; }
        folders.insert(path);
        std::vector<std::string> inner;
        list_recursive(root, "assets/", full, path, w.files, &ignore, mounted, &inner);
        folders.insert(inner.begin(), inner.end());
    }
    w.only.insert(w.only.end(), gone.begin(), gone.end());  // a folder that went with its last file
    w.folders.assign(folders.begin(), folders.end());
    std::ranges::sort(w.files, {}, [](const auto& f) -> const std::string& { return f.first; });
    w.files.erase(std::unique(w.files.begin(), w.files.end(), [](const auto& x, const auto& y) { return x.first == y.first; }), w.files.end());
}

void Database::scan_of(const std::vector<std::string>& paths) {
    begin_scan(walk_of(paths), ScanMode::Unsure);
    while (true) {
        std::vector<std::shared_ptr<jobs::Counter>> waits;
        {
            const std::unique_lock poll_lock(poll_mutex_);
            const std::unique_lock lock(records_mutex_);
            (void)go_on_locked(kNoEnd);
            if (jobs::started()) for (const auto& p : pending_) if (names(paths, p->relative)) waits.push_back(p->done);
        }
        if (waits.empty()) return;
        for (const auto& c : waits) if (!c->done()) {
            const core::LoadWait held("a scan finishing named imports");
            jobs::wait(*c);
        }
    }
}

std::function<Database::Walk()> Database::walker(ScanMode mode) const { return walker(mode, WalkShare{}); }

std::function<Database::Walk()> Database::walker(ScanMode mode, WalkShare share) const {
    const auto view = std::make_shared<View>();
    {
        const std::unique_lock lock(records_mutex_);
        *view = view_locked();
        view->spent = std::exchange(spent_, nullptr);
    }
    return [view, mode, share = std::move(share), mounted = share.only.empty() ? std::vector<GamePackage>{} : bare_packages()] {
        view->spent.reset();  // freed here: many small strings
        Walk w;
        w.named = !share.only.empty();
        w.only = share.only;
        if (w.named) list_named(*view->root, mounted, w);
        look(*view, share, mode, w);
        return w;
    };
}

bool Database::sets_written() const noexcept { return waits_for_sets_.load(std::memory_order_acquire) && set_writes_->any(); }

std::function<std::vector<std::string>()> Database::set_look() const {
    return [writes = set_writes_, root = resolved_, now = monotonic_now()] {
        const auto stat = [](const std::string& path, void* of, platform::FileInfo& out) { return platform::stat(checked_path(*static_cast<const platform::ResolvedRoot*>(of), path), out); };
        return writes->due(now, stat, const_cast<platform::ResolvedRoot*>(root.get()));
    };
}

// The changed files of texture sets: those of a set that is still being written wait, those of a whole one are read here and go together.
// `later`: of whole sets past this walk's share, for the next one.
void Database::look_at_sets(const View& v, const WalkShare& share, Walk& w, std::set<std::string, std::less<>>& waits, std::set<std::string, std::less<>>& later, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& ready) {
    std::vector<SetWrites::Set> sets;
    std::map<std::string, platform::FileInfo, std::less<>> seen;
    for (const auto& r : v.records) {
        if (!is_texture_set_path(r->path)) continue;
        SetWrites::Set s{r->path, {}, {}};
        for (const std::string& d : r->dependencies) if (!is_settings_file(d)) s.maps.push_back(d);
        const auto add = [&](const std::string& path) {
            const auto* file = listed_file(w.files, path);
            if (file == nullptr) return;
            seen.insert_or_assign(path, file->second);
            bool stands = false;
            v.by_path.each(path_key(path), [&](std::size_t p) {
                const AssetRecord& of = *v.records[p];
                stands = stands || (of.path == path && stamp_verdict(file->second, of.size, of.modified_ns, of.stamp_settled, of.changed_ns) != StampVerdict::Differs);
            });
            if (!stands) s.moved.push_back(path);
        };
        add(s.path);
        for (const std::string& path : s.maps) add(path);
        if (!s.moved.empty()) sets.push_back(std::move(s));
    }
    SetWrites::Look found = v.set_writes->look(sets, seen, v.clocks.monotonic_ns != 0 ? v.clocks.monotonic_ns : platform::monotonic_ns());
    waits = std::move(found.waits);
    std::uint64_t bytes = v.held_bytes;
    std::size_t sources = v.held;
    for (std::vector<std::string>& files : found.whole) {
        std::uint64_t size = 0;
        for (const std::string& path : files) if (const auto* file = listed_file(w.files, path); file != nullptr) size += file->second.size;
        if (sources != 0 && (sources + files.size() > share.sources || bytes + size > share.bytes)) { later.insert(files.begin(), files.end()); continue; }
        std::map<std::string, std::vector<std::uint8_t>, std::less<>> read;
        bool whole = true;
        for (const std::string& path : files) {
            const auto* file = listed_file(w.files, path);
            platform::FileInfo after;
            const std::string full = checked_path(*v.root, path);
            whole = whole && file != nullptr && platform::read_file(full, read[path]) && platform::stat(full, after) && after.size == file->second.size && after.modified_ns == file->second.modified_ns;
        }
        // one that is open elsewhere or changed meanwhile: the next walk reads them all
        if (!whole) { waits.insert(files.begin(), files.end()); continue; }
        v.set_writes->took(files);
        sources += files.size();
        bytes += size;
        ready.merge(read);
        w.together.push_back(std::move(files));
    }
}

void Database::look(const View& v, const WalkShare& share, ScanMode mode, Walk& w) {
    const auto stopped = [&] { return share.stop != nullptr && share.stop->load(std::memory_order_acquire); };
    w.pass = v.pass;
    w.serial = v.serial;
    w.settings_asked = v.settings_asked;
    w.stop = share.stop;
    w.manifest_was = v.manifest;
    std::vector<GamePackage> packages;
    std::vector<PackageTools> tools;
    if (w.named) w.packages = v.packages_seen;  // no named file is a package's
    else if (v.packages) {
        std::string error;
        w.refused = !read_packages(v.folder, packages, error, &tools);
        if (w.refused) { packages.clear(); tools.clear(); }
        w.packages = packages_hash(packages, tools, w.refused ? std::string_view(error) : std::string_view());
        if (w.refused || w.packages != v.packages_seen) return;  // the pass mounts them first
    }
    {
        // another program wrote the manifest (git, a converter, an editor of the file): its ids and settings are the entries' now
        Manifest now = *v.manifest;
        w.reloaded = !w.named && now.changed_on_disk() && now.reload();
        w.manifest = std::make_shared<const Manifest>(std::move(now));
    }
    const Manifest& manifest = *w.manifest;
    const std::vector<std::string> ignore = ignore_patterns_of(*v.root);
    if (!w.named) {
        if (std::string dir, error; v.root->inside("assets", dir, error)) list_recursive(*v.root, "assets/", dir, {}, w.files, &ignore, packages, &w.folders);
        std::sort(w.folders.begin(), w.folders.end());
        w.folders_moved = w.folders != *v.folders;
    }
    add_files_of(packages, ignore, w.files);

    Standing standing(*v.root);
    // a record whose entry has another id takes that id, or goes where its own is another present source's; the frame does it first
    enum : std::uint8_t { Stands, Adopts, Drops };
    std::vector<std::uint8_t> stray(v.records.size(), Stands);
    if (!w.named && (v.reconcile || w.reloaded)) {
        for (std::size_t i = 0; i < v.records.size(); ++i) {
            const AssetRecord& r = *v.records[i];
            const ManifestEntry* own = manifest.find(r.id);
            if (own != nullptr && own->path == r.path) continue;
            const ManifestEntry* named = manifest.find_path(r.path);
            if (named != nullptr && named->id == r.id) continue;
            if (r.in_flight) { w.strays_in_flight = true; continue; }
            if (named != nullptr) stray[i] = Adopts;
            else if (own != nullptr && standing.apart(own->path, r.path) && standing.holds(r.path)) stray[i] = Drops;
            else continue;
            w.strays.push_back({r.path, stray[i] == Drops ? own->path : std::string()});
        }
    }
    const auto entry_of = [&](std::size_t at) { return stray[at] == Adopts ? manifest.find_path(v.records[at]->path) : manifest.find(v.records[at]->id); };

    // the volume's clock of this look: taken once, before the read of any file it judges, for a stamp the wall clock already puts past the margin
    const std::int64_t wall = v.clocks.wall_ns != 0 ? v.clocks.wall_ns : platform::wall_ns();
    bool clock_tried = false, clock_have = false;
    std::int64_t clock = v.clocks.volume_ns;
    const auto settles = [&](std::int64_t stamp) {
        if (v.read_only || wall <= stamp || wall - stamp <= kStampSettleNs) return false;
        if (!clock_tried) { clock_tried = true; clock_have = v.clocks.volume_ns != 0 || volume_clock_ns(v.cache, clock); }
        return clock_have && stamp_settles(stamp, clock);
    };
    const auto place = [&](std::string_view path) {
        const auto [at, added] = w.places.try_emplace(std::string(platform::parent_path(path)));
        if (!added) return;
        const GamePackage* p = package_for(packages, path);
        at->second.licence = p != nullptr ? p->licence : folder_licence(*v.root, path, manifest.default_licence());
        at->second.provenance = p != nullptr ? Provenance{"package", p->name, p->version} : folder_provenance(*v.root, path);
    };

    std::set<std::string, std::less<>> set_waits, set_later;
    std::map<std::string, std::vector<std::uint8_t>, std::less<>> set_ready;
    if (v.set_writes != nullptr && mode == ScanMode::Stamps) look_at_sets(v, share, w, set_waits, set_later, set_ready);

    std::vector<bool> seen(v.records.size(), false), read(v.records.size(), false);
    std::vector<std::size_t> fresh;  // in w.sources: those no record and no entry names
    std::set<std::string, std::less<>> settings;  // files these records or a source read here import with and no record stands for: settings, and what assets/.ignore leaves out
    const auto recorded = [&](std::string_view path) {
        bool found = false;
        v.by_path.each(path_key(path), [&](std::size_t p) { found = found || v.records[p]->path == path; });
        return found;
    };
    constexpr std::uint64_t kMostKept = 256u << 20u;  // past it a source keeps its hash and its import reads it again
    std::uint64_t kept = 0, bytes = v.held_bytes, verify_bytes = 0;
    std::size_t sources = v.held;
    bool verified_one = false, new_picture = false;
    const std::size_t count = w.files.size();
    const std::size_t first = static_cast<std::size_t>(std::ranges::lower_bound(w.files, v.read_from, {}, [](const auto& f) -> const std::string& { return f.first; }) - w.files.begin());
    for (std::size_t k = 0; k < count; ++k) {
        if (stopped()) return;
        const std::size_t i = first + k < count ? first + k : first + k - count;
        const auto& [rel, fi] = w.files[i];
        if (is_settings_file(rel)) continue;
        std::size_t at = SharedIndex::npos;
        v.by_path.each(path_key(rel), [&](std::size_t p) {
            if (v.records[p]->path != rel) return;
            seen[p] = true;
            if (stray[p] != Drops && p < at) at = p;
        });
        const ManifestEntry* listed = manifest.find_path(rel);
        // a source no entry names is not part of a refusing database: no entry, no id, and a record the index kept of it goes
        if (v.refuse && listed == nullptr) {
            if (at != SharedIndex::npos) w.gone.push_back({rel, false, false, {}});
            continue;
        }
        const AssetRecord* r = at != SharedIndex::npos ? v.records[at].get() : nullptr;
        Walk::Source s;
        s.file = static_cast<std::uint32_t>(i);
        bool entry = false;  // the entry of a source that is here says missing, names its old place or went
        if (r != nullptr) {
            const ManifestEntry* e = entry_of(at);
            if (e != nullptr && listed == nullptr && !standing.apart(e->path, r->path)) s.moved_from = e->path;
            entry = e == nullptr ? listed == nullptr : e->missing || !s.moved_from.empty();
        }
        StampVerdict verdict = r == nullptr ? StampVerdict::Differs : stamp_verdict(fi, r->size, r->modified_ns, r->stamp_settled, r->changed_ns);
        if (r != nullptr && verdict == StampVerdict::Same && !v.read_only && r->changed_ns == 0 && fi.changed_ns != 0) w.met.push_back(static_cast<std::uint32_t>(i));
        if (v.read_only && verdict == StampVerdict::Unsure) verdict = StampVerdict::Same;  // a mounted build is never read for this
        if (!v.read_only && mode == ScanMode::Verify && verdict == StampVerdict::Same) verdict = StampVerdict::Unsure;
        bool reads = verdict == StampVerdict::Differs;
        if (reads && set_waits.contains(rel)) continue;
        if (reads && set_later.contains(rel)) { w.left.push_back(s.file); continue; }
        const auto given = set_ready.find(rel);
        if (reads && given == set_ready.end() && sources != 0 && (sources >= share.sources || bytes + fi.size > share.bytes)) { w.left.push_back(s.file); continue; }
        if (verdict != StampVerdict::Same) s.settled = settles(fi.modified_ns);
        // the editor reads an unsure record it has read only once it can settle or its change time moved, and within the byte budget of the pass
        if (verdict == StampVerdict::Unsure) reads = mode != ScanMode::Stamps || ((s.settled || r->stamp_settled || !v.checked.contains(r->id.value)) && !(verified_one && verify_bytes >= v.verify_budget));
        const bool moved = verdict == StampVerdict::Unsure && r->stamp_settled;
        // a source that cannot be read (it is being written) leaves the share to the others and is the next walk's
        if (given != set_ready.end()) s.bytes = std::move(given->second);
        if (reads && (given != set_ready.end() || platform::read_file(checked_path(*v.root, rel), s.bytes))) {
            s.read = true;
            if (verdict == StampVerdict::Differs) { ++sources; bytes += s.bytes.size(); } else { verify_bytes += fi.size; verified_one = true; }
            s.hash = core::sha256(s.bytes);
            if ((r != nullptr && r->content_hash == s.hash && r->imported) || (kept != 0 && kept + s.bytes.size() > kMostKept)) s.bytes = {}; else kept += s.bytes.size();
            if (r != nullptr) read[at] = true;
            if (const Importer* imp = importer_for(rel); imp != nullptr && imp->dependencies != nullptr)
                for (std::string& d : imp->dependencies(rel)) if (is_settings_file(d)) settings.insert(std::move(d));
        }
        if (moved && !s.read) { ++w.moved.count; w.moved.bytes += r->size; }
        if (!s.read && !entry) continue;
        place(rel);
        new_picture = new_picture || (listed == nullptr && takes_new_picture_settings(rel));
        if (r == nullptr && listed == nullptr) fresh.push_back(w.sources.size());
        w.sources.push_back(std::move(s));
    }
    if (new_picture) w.new_pictures = project_new_pictures(*v.root);
    w.held = v.held_bytes;
    w.took = sources - v.held;

    w.compared = !w.named && (v.compare || w.reloaded || mode != ScanMode::Stamps);
    w.first_look = !w.named && v.first_look;
    std::unordered_set<std::uint64_t> arrived;  // the content of new sources, by the first bytes of its hash
    if (w.named) for (const Walk::Source& s : w.sources) if (s.read) arrived.insert(first_bytes(s.hash));
    // an asset is known by its record's hash and any other file is read once, so an open reads no model's textures again
    std::map<std::string, std::optional<core::Sha256>> known;
    if (w.first_look) for (const auto& r : v.records) known.emplace(r->path, r->content_hash);
    std::unordered_multimap<std::uint64_t, std::string> gone;
    // names the walk did not meet and the volume opens a file for, by that file: one blind to case or Unicode form does
    enum class Tell : std::uint8_t { Quiet, Row, Entry };  // what tells of one left: nothing, its row of w.gone, a row for its entry
    struct Answered { std::string was; std::uint64_t spelled; Tell tell; std::size_t row; };
    std::multimap<Standing::File, Answered> answered;
    std::unordered_set<std::uint64_t> arrived_names;
    for (const std::size_t k : fresh) arrived_names.insert(spelling(w.files[w.sources[k].file].first));
    const auto note_answered = [&](const std::string& path, Tell tell, std::size_t row) {
        Standing::File file;
        if (!standing.answers(path, file)) return false;
        answered.emplace(file, Answered{path, spelling(path), tell, row});
        return true;
    };
    const auto note_gone = [&](std::size_t i, Tell tell) {
        const AssetRecord& r = *v.records[i];
        // the manifest gave its id to another source that is there: the record alone goes
        if (const ManifestEntry* e = entry_of(i); e != nullptr && e->path != r.path && standing.apart(e->path, r.path)) return;
        if (!note_answered(r.path, tell, w.gone.size())) gone.emplace(first_bytes(r.content_hash), r.path);
    };
    IntermediateFiles intermediates;
    for (std::size_t i = 0; i < v.records.size(); ++i) {
        if (stopped()) return;
        const AssetRecord& r = *v.records[i];
        if (stray[i] == Drops) continue;
        for (const std::string& d : r.dependencies) if (is_settings_file(d) || (!v.read_only && !recorded(d))) settings.insert(d);
        if (w.named && !names(w.only, r.path)) {
            // what stands elsewhere is not looked at; one whose content or name arrived counts as gone by its file alone
            if (arrived.contains(first_bytes(r.content_hash)) || (!fresh.empty() && arrived_names.contains(spelling(r.path)))) note_gone(i, Tell::Quiet);
            continue;
        }
        if (!seen[i]) {
            note_gone(i, Tell::Row);
            w.gone.push_back({r.path, true, false, {}});
            continue;
        }
        if (!r.stamp_settled && r.modified_ns >= 0 && !read[i] && !v.checked.contains(r.id.value)) { ++w.unsure.count; w.unsure.bytes += r.size; }
        if (r.in_flight) continue;
        if ((w.first_look || w.named || mode != ScanMode::Stamps) && (r.missing_intermediates || (r.imported && !intermediates.complete(r)))) {
            w.incomplete.push_back(v.records[i]);
            w.misfits.push_back(r.id);
            place(r.path);
            continue;
        }
        const Importer* imp = importer_for(r.path);
        const ManifestEntry* e = entry_of(i);
        bool misfit = imp != nullptr && ((r.imported && import_outdated(r, *imp, e)) || (!r.imported && r.error == kNoImporter));
        // one whose source could not be read when its import ran, once it can be
        if (!misfit && !r.imported && r.error == kUnread) { platform::MappedFile there; misfit = there.open(checked_path(*v.root, r.path)); }
        // a retry: every import that failed is asked for once more
        if (!misfit && share.failed && imp != nullptr && !r.imported && !r.error.empty()) { w.again.push_back(r.id); place(r.path); continue; }
        if (!misfit && (w.compared || w.named)) {
            const Under under = under_settings(*v.root, r, e);
            misfit = under == Under::Other;
            if (under == Under::Learnt) w.learnt.push_back(r.id);
        }
        const bool moved = !misfit && w.first_look && settings_moved(*v.root, r, e, known);
        if (!misfit && !moved) continue;
        (misfit ? w.misfits : w.again).push_back(r.id);
        place(r.path);
    }
    w.unsure.count += w.moved.count;
    w.unsure.bytes += w.moved.bytes;
    // the entries without a record: a fresh clone, a cache that went, a manifest git brought without the folder's new name
    const bool tells = !w.named && !v.refuse && !v.read_only && w.left.empty() && (w.compared || w.took != 0);
    std::unordered_set<std::uint64_t> spellings;  // of every file, once an entry needs them
    if (tells || !fresh.empty()) for (const ManifestEntry& e : manifest.entries()) {
        if (stopped()) return;
        const bool asks = tells && !e.missing;
        if ((!asks && !arrived_names.contains(spelling(e.path))) || recorded(e.path) || listed_file(w.files, e.path) != nullptr) continue;
        if (note_answered(e.path, asks ? Tell::Entry : Tell::Quiet, 0) || !asks) continue;
        // a volume that tells the names apart opens nothing: the entry says what stands beside it
        if (spellings.empty()) for (const auto& f : w.files) spellings.insert(spelling(f.first));
        if (spellings.contains(spelling(e.path)) && !standing.holds(e.path)) w.gone.push_back({e.path, true, true, {}});
    }
    // a new source that is the file such a name opens is that asset under a new spelling, whatever it holds now; of two names of one file the like one
    for (const bool alike : {true, false}) for (const std::size_t k : fresh) {
        if (answered.empty()) break;
        Walk::Source& s = w.sources[k];
        Standing::File file;
        if (!s.moved_from.empty() || !standing.answers(w.files[s.file].first, file)) continue;
        const std::uint64_t spelled = spelling(w.files[s.file].first);
        auto [was, end] = answered.equal_range(file);
        while (was != end && ((alike && was->second.spelled != spelled) || standing.holds(was->second.was))) ++was;
        if (was == end) continue;
        s.moved_from = std::move(was->second.was);
        answered.erase(was);
    }
    for (const auto& [file, left] : answered) {
        if (left.tell == Tell::Quiet || standing.holds(left.was)) continue;
        if (left.tell == Tell::Row) w.gone[left.row].respelled = true;
        else w.gone.push_back({left.was, true, true, {}});
    }
    // the places a source read here may have come from: those of its content where nothing is now
    for (const Walk::Source& s : w.sources) {
        if (!s.read) continue;
        for (auto was = gone.extract(first_bytes(s.hash)); !was.empty(); was = gone.extract(first_bytes(s.hash)))
            if (!standing.holds(was.mapped())) w.gone_content.insert(std::move(was));
    }

    // a settings file an import read: a change, a file that came or a file that went
    for (const std::string& d : settings) {
        if (w.named && !names(w.only, d)) {
            if (v.settings.get()->contains(d)) continue;
            const std::string full = checked_path(*v.root, d);
            platform::FileInfo there;
            std::vector<std::uint8_t> data;
            SettingsStamp stamp;
            if (platform::stat(full, there) && platform::read_file(full, data)) stamp = SettingsStamp{true, there.size, there.modified_ns, there.changed_ns, false, core::sha256(data)};
            w.settings.push_back({d, stamp, false, {}});
            continue;
        }
        const auto* file = listed_file(w.files, d);
        std::pair<std::string, platform::FileInfo> left_out;
        if (file == nullptr && !is_settings_file(d) && platform::stat(checked_path(*v.root, d), left_out.second)) file = &left_out;
        const SettingsState& state = *v.settings.get();
        const auto last = state.find(d);
        const bool had = last != state.end();
        SettingsStamp now;
        const auto read_it = [&] {
            std::vector<std::uint8_t> data;
            const bool settled = settles(file->second.modified_ns);
            if (!platform::read_file(checked_path(*v.root, d), data)) return false;
            now = SettingsStamp{true, file->second.size, file->second.modified_ns, file->second.changed_ns, settled && data.size() == file->second.size, core::sha256(data)};
            return true;
        };
        if (file == nullptr) {
            if (had && !last->second.present) continue;
        } else if (!had) {
            (void)read_it();
        } else if (!last->second.present) {
            if (!read_it()) continue;
        } else {
            StampVerdict verdict = stamp_verdict(file->second, last->second.size, last->second.modified_ns, last->second.settled, last->second.changed_ns);
            if (v.read_only && verdict == StampVerdict::Unsure) verdict = StampVerdict::Same;
            if (!v.read_only && mode == ScanMode::Verify && verdict == StampVerdict::Same) verdict = StampVerdict::Unsure;
            if (verdict == StampVerdict::Same) continue;
            (void)read_it();
            if (now == last->second) continue;
        }
        const bool changed = had && (now.present != last->second.present || now.hash != last->second.hash);
        w.settings.push_back({d, now, changed, {}});
    }

    // the assets that read a file which came, went or changed: they import again, one that failed with it too
    std::unordered_map<std::string_view, std::vector<AssetId>*> touched;
    for (Walk::Source& s : w.sources) if (s.read) touched.emplace(w.files[s.file].first, &s.readers);
    for (Walk::Gone& g : w.gone) if (g.listed) touched.emplace(g.path, &g.readers);
    for (Walk::Settings& s : w.settings) if (s.changed) touched.emplace(s.path, &s.readers);
    // what an import enters into its key and no record or settings file has the hash of: read here, so the pass reads none
    std::unordered_map<std::string_view, const core::Sha256*> read_here;
    for (const Walk::Source& s : w.sources) if (s.read) read_here.emplace(w.files[s.file].first, &s.hash);
    const auto others_of = [&](std::string_view path, const std::vector<std::string>& before) {
        const Importer* imp = importer_for(path);
        if (imp == nullptr || stopped()) return;
        for (const std::string& d : fold_dependencies(declared_dependencies(*imp, path, before))) {
            if (is_settings_file(d) || w.others.contains(d) || recorded(d)) continue;
            if (const auto at = read_here.find(d); at != read_here.end()) w.others.emplace(d, *at->second);
            else w.others.merge(snapshot_dependencies(*v.root, std::span<const std::string>(&d, 1)));
        }
    };
    if (!touched.empty())
        for (const auto& r : v.records)
            for (const std::string& d : r->dependencies)
                if (const auto at = touched.find(d); at != touched.end() && (at->second->empty() || at->second->back() != r->id)) { at->second->push_back(r->id); place(r->path); others_of(r->path, r->dependencies); }
    std::unordered_set<std::uint64_t> asked;
    for (const auto* ids : {&w.misfits, &w.again}) for (const AssetId id : *ids) asked.insert(id.value);
    if (asked.empty() && w.sources.empty()) return;
    for (const Walk::Source& s : w.sources) others_of(w.files[s.file].first, {});
    for (const auto& r : v.records) if (!r->dependencies.empty() && (asked.contains(r->id.value) || read_here.contains(r->path))) others_of(r->path, r->dependencies);
}

bool Database::passes_stop(const Walk* w) const noexcept {
    return dropping_.load(std::memory_order_acquire) || (w != nullptr && w->stop != nullptr && w->stop->load(std::memory_order_acquire));
}

std::size_t Database::poll(Walk walk, bool write) { return poll(std::move(walk), write, kNoEnd); }

std::size_t Database::poll(Walk walk, bool write, std::int64_t budget_ns) {
    const std::int64_t until = end_after(budget_ns);
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    if (!walk.named && walk.pass != pass_.load(std::memory_order_acquire)) return 0;
    return begin_pass_locked(std::move(walk), ScanMode::Stamps, write, until);
}

std::size_t Database::poll_on(std::int64_t budget_ns) {
    const std::int64_t until = end_after(budget_ns);
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    return passes_stop(nullptr) ? 0 : go_on_locked(until);
}

std::size_t Database::pass_locked(ScanMode mode, bool write) {
    if (passes_stop(nullptr)) return 0;
    drop_walk_locked();
    publish_touched_locked();
    Walk w;
    look(view_locked(), WalkShare{}, mode, w);
    return begin_pass_locked(std::move(w), mode, write, kNoEnd);
}

std::size_t Database::begin_pass_locked(Walk walk, ScanMode mode, bool write, std::int64_t until) {
    if (passes_stop(&walk)) return 0;
    if (walk.packages != packages_seen_) {
        const std::size_t before = events_.size();
        drop_walk_locked();
        pass_.fetch_add(1, std::memory_order_release);
        const bool mounted = refresh_packages();
        if (!mounted) { manifest_waits_ = false; left_beside_.store(0, std::memory_order_release); }  // no walk reads on until they do
        publish_touched_locked();
        say_open_locked();
        const std::size_t raised = events_.size() - before;
        return raised + (mounted && until == kNoEnd ? pass_locked(mode, write) : 0);
    }
    if (walk.refused) {  // no look stands until the packages read
        left_beside_.store(0, std::memory_order_release);
        return std::exchange(manifest_waits_, false) ? go_on_locked(until) : 0;
    }
    if (under_way_ != nullptr) {
        if (until != kNoEnd) return go_on_locked(until);
        drop_walk_locked();
    }
    // the file's entries were laid over a manifest that has moved on: the imports end first, and a walk looks again
    if (walk.reloaded && !manifest_.same_as(*walk.manifest_was)) {
        if (until == kNoEnd) return pass_locked(mode, write);
        manifest_waits_ = true;
        return go_on_locked(until);
    }
    manifest_waits_ = false;
    walk.mode = mode;
    walk.write = write;
    if (walk.named) {  // beside the folders of the last pass, not of the one it looked at
        for (const std::string& f : *folders_) if (!names(walk.only, f)) walk.folders.push_back(f);
        std::ranges::sort(walk.folders);
        walk.folders.erase(std::unique(walk.folders.begin(), walk.folders.end()), walk.folders.end());
        walk.folders_moved = walk.folders != *folders_;
    }
    const bool rests = rests_locked(walk);
    pass_.fetch_add(1, std::memory_order_release);
    std::erase_if(fresh_readers_, [&](const auto& f) { return f.second.serial <= walk.serial; });
    under_way_ = std::make_shared<Walk>(std::move(walk));
    if (!under_way_->others.empty()) others_ = std::move(under_way_->others);
    if (!rests) return go_on_locked(until);
    end_walk_locked();
    return 0;
}

bool Database::rests_locked(const Walk& w) const {
    if (!w.sources.empty() || !w.gone.empty() || !w.settings.empty() || !w.misfits.empty() || !w.again.empty() || !w.learnt.empty() || !w.met.empty() || !w.strays.empty() || w.reloaded || w.folders_moved) return false;
    const std::lock_guard vlock(verified_mutex_);
    return verified_.empty() && pending_.empty() && due_.empty() && rebases_.empty() && rebase_run_ == nullptr;
}

std::size_t Database::go_on_locked(std::int64_t until) {
    JAGE_PROFILE_ZONE("poll", "assets");
    const std::size_t before = events_.size();
    const bool taken = under_way_ == nullptr || take_walk_locked(*under_way_, until);
    if (taken && !passes_stop(under_way_.get()) && take_due_locked(until)) {
        (void)apply_finished(until, true);
        (void)step_rebase_locked(until);
    }
    publish_touched_locked();
    if (passes_stop(under_way_.get())) drop_walk_locked();
    else if (taken && under_way_ != nullptr) end_walk_locked();
    const std::size_t raised = events_.size() - before;
    pass_events_ += raised;
    say_open_locked();
    return raised;
}

// What is left of the pass under way goes, the next walk finds it again; only what this one was first to see stays asked for.
void Database::drop_walk_locked() {
    const std::shared_ptr<Walk> w = std::exchange(under_way_, nullptr);
    if (w == nullptr || !w->begun) return;
    for (std::size_t i = w->at_settings; i < w->settings.size(); ++i) if (w->settings[i].changed) ask_readers_locked(*w, w->settings[i].path, w->settings[i].readers);
    if (w->compared) ++settings_asked_;
    if (w->reloaded || !w->strays.empty()) reconcile_due_ = true;
}

void Database::say_open_locked() {
    const bool rebases = rebase_run_ != nullptr ? rebase_run_->ended.load(std::memory_order_acquire) : !rebases_.empty() && rebase_due_locked();
    pass_open_.store(under_way_ != nullptr || (!due_.empty() && !manifest_waits_ && pending_.size() < kMostWaiting) || rebases, std::memory_order_release);
    if (!pass_open() && std::exchange(pass_events_, 0) != 0) revision_.fetch_add(1, std::memory_order_release);
}

const std::string* Database::licence_in(const Walk& w, std::string_view path) {
    const auto at = w.places.find(std::string(platform::parent_path(path)));
    return at != w.places.end() ? &at->second.licence : nullptr;
}

bool Database::take_walk_locked(Walk& w, std::int64_t until) {
    if (!w.begun) {
        w.begun = true;
        if (w.reloaded) {
            if (manifest_.clashes() != w.manifest->clashes()) ++pass_events_;  // the window marks the sources of one id
            manifest_ = *w.manifest;
            manifest_touched_ = true;
        }
        else manifest_.saw_file(*w.manifest);
        if (w.folders_moved && w.folders != *folders_) { folders_ = std::make_shared<const std::vector<std::string>>(std::move(w.folders)); folders_revision_.fetch_add(1, std::memory_order_release); }
        take_notes_locked();
        // the settings first: the imports of this pass run under them
        for (const Walk::Settings& s : w.settings)
            if (s.changed || !settings_state_.get()->contains(s.path)) settings_state_.own()[s.path] = s.now;
            else if (SettingsStamp& held = settings_state_.own()[s.path]; held.present && held.hash == s.now.hash) held = s.now;  // its stamp alone moved or settled
    }
    std::size_t adopted = 0, dropped = 0;
    const auto turn = [&](std::size_t& at, std::size_t count, const auto& take) {
        while (at < count) {
            if (passes_stop(&w)) return false;
            take(at++);
            if (over(until)) return false;
        }
        return true;
    };
    const bool strays = turn(w.at_stray, w.strays.size(), [&](std::size_t i) { if (const std::size_t at = record_at_locked(w.strays[i].path); at != SharedIndex::npos && !take_stray_locked(at, &w.strays[i].other, nullptr, adopted, dropped)) w.strays_in_flight = true; });
    if (adopted + dropped > 0) core::emit(core::Severity::Info, "assets", "index: " + std::to_string(adopted) + " records took the id their manifest entry names, " + std::to_string(dropped) + " gave up another source's id");
    if (!strays) return false;
    if (!turn(w.at_incomplete, w.incomplete.size(), [&](std::size_t i) {
            const auto& was = w.incomplete[i];
            const std::size_t at = record_of_locked(was->id);
            if (at == SharedIndex::npos || published_[at] != was || records_[at].in_flight) return;
            invalidate_intermediates_locked(at);
        })) return false;
    if (!turn(w.at_source, w.sources.size(), [&](std::size_t i) { take_source_locked(w, w.sources[i]); })) return false;
    if (!turn(w.at_together, w.together.size(), [&](std::size_t i) {
            ++together_serial_;
            for (const std::string& path : w.together[i]) if (const std::size_t at = record_at_locked(path); at != SharedIndex::npos) together_[records_[at].id.value] = together_serial_;
        })) return false;
    // gone: the record goes, the manifest entry stays marked missing until prune; not while the source it moved to may be among those left
    if (w.left.empty() && !turn(w.at_gone, w.gone.size(), [&](std::size_t i) { take_gone_locked(w, w.gone[i]); })) return false;
    if (!turn(w.at_settings, w.settings.size(), [&](std::size_t i) { if (w.settings[i].changed) ask_readers_locked(w, w.settings[i].path, w.settings[i].readers); })) return false;
    const auto ask = [&](AssetId id, bool again) {
        const std::size_t at = record_of_locked(id);
        if (at != SharedIndex::npos && !records_[at].in_flight && (again || misfit_locked(records_[at]))) ask_import_locked(id, again, licence_in(w, records_[at].path));
    };
    if (!turn(w.at_misfit, w.misfits.size(), [&](std::size_t i) { ask(w.misfits[i], false); })) return false;
    if (!turn(w.at_again, w.again.size(), [&](std::size_t i) { ask(w.again[i], true); })) return false;
    // an index from before the change time, or an import's own look on Windows, takes the first one a walk meets
    if (!turn(w.at_met, w.met.size(), [&](std::size_t i) {
            const auto& [rel, fi] = w.files[w.met[i]];
            const std::size_t at = record_at_locked(rel);
            if (at == SharedIndex::npos || records_[at].changed_ns != 0 || stamp_verdict(fi, records_[at].size, records_[at].modified_ns, records_[at].stamp_settled, 0) != StampVerdict::Same) return;
            edit_record_locked(at).changed_ns = fi.changed_ns;
            settled_since_load_ = poll_save_due_ = true;
        })) return false;
    return turn(w.at_learnt, w.learnt.size(), [&](std::size_t i) {
        const std::size_t at = record_of_locked(w.learnt[i]);
        if (at == SharedIndex::npos || records_[at].import_settings_known) return;
        const ManifestEntry* e = std::as_const(manifest_).find(w.learnt[i]);
        AssetRecord& r = edit_record_locked(at);
        r.import_settings = core::json::write(e != nullptr ? e->settings : core::json::Value());
        r.import_settings_known = true;
    });
}

void Database::end_walk_locked() {
    const std::shared_ptr<Walk> w = std::exchange(under_way_, nullptr);
    if (w->named) { report_imports(); spent_ = w; return; }  // it says nothing of the other sources
    if (w->left.empty() && listing_.load(std::memory_order_acquire) != Listing::Refuse) listed_.store(true, std::memory_order_release);
    reconcile_due_ = w->strays_in_flight;
    if (w->compared) settings_compared_ = w->settings_asked;
    if (w->first_look) settings_checked_ = true;
    unsure_left_ = w->unsure;
    moved_left_ = w->moved;
    read_from_ = w->left.empty() ? std::string() : w->files[w->left.front()].first;
    sources_left_.store(w->left.size(), std::memory_order_release);
    left_beside_.store(w->took != 0 ? ~std::uint64_t{0} : w->held, std::memory_order_release);
    report_imports();
    spent_ = w;
    if (w->mode != ScanMode::Stamps || !platform::read_only_root(root_).empty()) return;
    if (w->unsure.count > 0 && !verify_announced_) {
        verify_announced_ = true;
        char mb[32];
        std::snprintf(mb, sizeof mb, "%.1f", static_cast<double>(w->unsure.bytes) / (1024.0 * 1024.0));
        core::emit(core::Severity::Info, "assets", "verifying " + std::to_string(w->unsure.count) + " sources, " + mb + " MB, against the index in the background; jage assets scan does it at once");
    }
    if (w->unsure.count != 0) return;
    if (verify_announced_ && !verify_finished_said_) {
        verify_finished_said_ = true;
        core::emit(core::Severity::Info, "assets", "the sources are verified against the index");
    }
    // an index with unsettled records or older change times is written once when none is left to read; a busy lock tries at the next pass
    if (w->write && poll_save_due_ && settled_since_load_ && save_index_generation(published_, replaced_, index_generation_, IndexWrite::Skip)) poll_save_due_ = false;
}

// A source a bind verified is settled here and not read again.
void Database::take_notes_locked() {
    std::vector<Note> notes;
    {
        const std::lock_guard vlock(verified_mutex_);
        notes = std::exchange(verified_, {});
    }
    if (!platform::read_only_root(root_).empty()) return;
    for (const Note& n : notes) {
        const std::size_t at = record_at_locked(n.path);
        if (at == SharedIndex::npos) continue;
        if (!proves(n, records_[at])) continue;
        settle(edit_record_locked(at), n.changed_ns);
        note_checked_locked(records_[at].id, true);
        settled_since_load_ = true;
    }
}

void Database::take_source_locked(Walk& w, Walk::Source& s) {
    const auto& [rel, fi] = w.files[s.file];
    const Manifest& manifest = manifest_;
    std::size_t at = record_at_locked(rel);
    const auto place = w.places.find(std::string(platform::parent_path(rel)));
    const std::string licence = place != w.places.end() ? place->second.licence : licence_for_with_default(rel, manifest.default_licence());
    const auto listed_anew = [&](AssetId id) {
        ManifestEntry e;
        e.id = id;
        e.path = rel;
        e.licence = licence;
        e.provenance = place != w.places.end() ? place->second.provenance : provenance_for(rel);
        if (!w.new_pictures.is_null() && takes_new_picture_settings(rel)) e.settings = w.new_pictures;
        return e;
    };
    // its source is here: an entry marked missing (by another checkout or a pass that saw it gone) is not, changed or not
    bool relisted = false;
    if (at != SharedIndex::npos) {
        const AssetId id = records_[at].id;
        if (const ManifestEntry* e = manifest.find(id); e != nullptr) {
            const std::string was = e->path;
            if (e->missing) { manifest_.find(id)->missing = false; manifest_touched_ = true; }
            // the index followed a move the manifest has not: the entry follows, unless its own path is still there or another entry holds this one
            if (was != rel && was == s.moved_from && manifest.find_path(rel) == nullptr) { manifest_.move(id, rel); manifest_touched_ = true; }
        } else if (manifest.find_path(rel) == nullptr) {
            // the index knows a source the manifest lists nowhere (a manifest copied over the project, a merge that dropped its lines): the entry returns under the id the index gave, as a scan without the index lists it, and imports again under its settings
            ManifestEntry back = listed_anew(id);
            back.subassets = records_[at].subassets;
            (void)manifest_.add(std::move(back));
            manifest_touched_ = relisted = true;
            events_.push_back(ChangeEvent{ChangeEvent::Added, id, rel});  // what a source new to the manifest raises, so poll() > 0 now and a listener hears of the entry before its import finishes
        }
    }
    const bool read_only = !platform::read_only_root(root_).empty();
    StampVerdict verdict = at == SharedIndex::npos ? StampVerdict::Differs : stamp_verdict(fi, records_[at].size, records_[at].modified_ns, records_[at].stamp_settled, records_[at].changed_ns);
    if (read_only && verdict == StampVerdict::Unsure) verdict = StampVerdict::Same;
    if (!read_only && w.mode == ScanMode::Verify && verdict == StampVerdict::Same) verdict = StampVerdict::Unsure;
    const ImportCall call{s.bytes.empty() ? nullptr : &s.bytes, 0, nullptr, &licence};
    if (!s.read || verdict == StampVerdict::Same) {
        if (relisted && !records_[at].in_flight) queue_import(at, ImportCall{nullptr, 0, nullptr, &licence});
        return;
    }
    sources_read_.fetch_add(1, std::memory_order_acq_rel);
    sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
    report_future(rel, fi.modified_ns);
    if (verdict == StampVerdict::Unsure && s.hash == records_[at].content_hash) {
        note_checked_locked(records_[at].id, true);
        const bool moved = records_[at].stamp_settled && fi.changed_ns != 0 && records_[at].changed_ns != fi.changed_ns;
        if (moved || (s.settled && !records_[at].stamp_settled)) {
            settle(edit_record_locked(at), fi.changed_ns);
            poll_save_due_ = poll_save_due_ || moved;
            settled_since_load_ = true;
        }
        if (relisted && !records_[at].in_flight) queue_import(at, call);
        return;
    }
    if (at == SharedIndex::npos) {
        AssetRecord nr;
        nr.path = rel;
        if (const ManifestEntry* e = manifest.find_path(rel); e != nullptr) {
            nr.id = e->id;
            if (e->missing) manifest_.find(e->id)->missing = false;
        } else {
            // the record this source was: its entry comes along, with its id and its settings
            const auto bring = [&](AssetId id) {
                nr.id = id;
                manifest_.move(id, rel);
                manifest_.find(id)->missing = false;
            };
            const auto follow = [&](std::size_t was) {
                if (was == SharedIndex::npos || manifest.find(records_[was].id) == nullptr) return;
                const AssetId id = records_[was].id;
                events_.push_back(ChangeEvent{ChangeEvent::Removed, id, records_[was].path});
                drop_record_locked(was);
                bring(id);
            };
            if (!s.moved_from.empty()) follow(record_at_locked(s.moved_from));
            if (const ManifestEntry* left = nr.id.valid() || s.moved_from.empty() ? nullptr : manifest.find_path(s.moved_from); left != nullptr) bring(left->id);
            // a missing entry with the same content is a move or rename and keeps its id
            for (auto [it, end] = w.gone_content.equal_range(first_bytes(s.hash)); it != end && !nr.id.valid(); ++it)
                if (const std::size_t was = record_at_locked(it->second); was != SharedIndex::npos && records_[was].content_hash == s.hash) follow(was);
            if (!nr.id.valid()) {
                do nr.id = AssetId::random(); while (manifest.find(nr.id) != nullptr);
                (void)manifest_.add(listed_anew(nr.id));
            }
        }
        manifest_touched_ = true;
        events_.push_back(ChangeEvent{ChangeEvent::Added, nr.id, rel});
        at = append_record_locked(std::move(nr));
        if (tracked_by_fallback(rel) && !tool_file_of(*tools_, rel)) core::emit(core::Severity::Info, "assets", rel + ": no importer for " + (lower_ext(rel).empty() ? std::string("a file without extension") : "the extension " + lower_ext(rel)) + ", tracked as raw data (assets/.ignore leaves a file out)");
    } else if (!relisted) {
        events_.push_back(ChangeEvent{ChangeEvent::Modified, records_[at].id, rel});
    }
    AssetRecord& r = edit_record_locked(at);
    r.size = fi.size;
    r.modified_ns = fi.modified_ns;
    r.changed_ns = fi.changed_ns;
    r.stamp_settled = s.settled;
    if (s.settled) settled_since_load_ = true;
    note_checked_locked(r.id, true);
    const Importer* imp = importer_for(rel);
    const bool same_content = !relisted && r.content_hash == s.hash && r.imported && (imp != nullptr ? !import_outdated(r, *imp, manifest.find(r.id)) : r.importer_version == 0);
    r.content_hash = s.hash;
    if (!same_content) queue_import(at, call);
    ask_readers_locked(w, rel, s.readers);
}

void Database::take_gone_locked(const Walk& w, const Walk::Gone& g) {
    const std::size_t at = record_at_locked(g.path);
    const auto miss = [&](AssetId id) {
        events_.push_back(ChangeEvent{ChangeEvent::Removed, id, g.path});
        if (std::as_const(manifest_).find(id) != nullptr) { manifest_.find(id)->missing = true; manifest_touched_ = true; raise_issue_locked(Issue{id, g.path, g.respelled ? kRespelled : "source missing"}); }
    };
    // its source took the record along to another place: what read the file where it was imports again
    if (at == SharedIndex::npos && g.listed) {
        if (const ManifestEntry* e = g.respelled ? std::as_const(manifest_).find_path(g.path) : nullptr; e != nullptr && !e->missing && record_of_locked(e->id) == SharedIndex::npos) miss(e->id);
        ask_readers_locked(w, g.path, g.readers);
    }
    if (at == SharedIndex::npos) return;
    if (!g.listed) { drop_record_locked(at); return; }
    const AssetId id = records_[at].id;
    // the manifest followed a move the index has not, so a present source carries the id: only the stale record goes
    const bool lives = id_index_.find(id.value, [&](std::size_t i) { return i != at && records_[i].id == id && listed_file(w.files, records_[i].path) != nullptr; }) != SharedIndex::npos;
    if (!lives) miss(id);
    drop_record_locked(at);
    ask_readers_locked(w, g.path, g.readers);
}

void Database::ask_readers_locked(const Walk& w, std::string_view path, const std::vector<AssetId>& readers) {
    const auto ask = [&](AssetId id) {
        const std::size_t at = record_of_locked(id);
        if (at == SharedIndex::npos) return;
        if (records_[at].in_flight) touched_in_flight_.insert(id.value);  // it read the old bytes
        else ask_import_locked(id, true, licence_in(w, records_[at].path));
    };
    for (const AssetId id : readers) ask(id);
    for (auto [it, end] = fresh_readers_.equal_range(std::string(path)); it != end; ++it) ask(it->second.id);
}

void Database::ask_import_locked(AssetId id, bool again, const std::string* licence) {
    const auto [at, added] = due_.try_emplace(id.value);
    if (added) due_order_.push_back(id);
    at->second.again = at->second.again || again;
    if (licence != nullptr) at->second.licence = *licence;
}

bool Database::misfit_locked(const AssetRecord& r) const {
    if (r.missing_intermediates) return true;
    const Importer* imp = importer_for(r.path);
    const ManifestEntry* e = manifest_.find(r.id);
    if (imp != nullptr && ((r.imported && import_outdated(r, *imp, e)) || (!r.imported && (r.error.empty() || r.error == kNoImporter || r.error == kUnread)))) return true;
    return !r.import_settings_known || r.import_settings != core::json::write(e != nullptr ? e->settings : core::json::Value());
}

// The imports due, as many as may wait at once for a caller that must not; false when its time is over.
bool Database::take_due_locked(std::int64_t until) {
    while (!due_order_.empty()) {
        if (passes_stop(under_way_.get()) || manifest_waits_) return true;
        // what a texture set waits for goes ahead of the bound: its ended imports count into it
        auto next = due_order_.begin();
        if (until != kNoEnd && pending_.size() >= kMostWaiting) next = std::ranges::find_if(due_order_, [&](AssetId of) { return together_.contains(of.value); });
        if (next == due_order_.end()) return true;
        const AssetId id = *next;
        due_order_.erase(next);
        const Due due = std::move(due_.extract(id.value).mapped());
        const std::size_t at = record_of_locked(id);
        if (at == SharedIndex::npos) continue;
        if (records_[at].in_flight) { if (due.again) touched_in_flight_.insert(id.value); continue; }
        if (!due.again && !misfit_locked(records_[at])) continue;
        // no walk has looked at its folder: the entry has the licence it was listed with
        const ManifestEntry* e = std::as_const(manifest_).find(id);
        const std::string* licence = due.licence ? &*due.licence : e != nullptr && !e->licence.empty() ? &e->licence : nullptr;
        queue_import(at, ImportCall{nullptr, 0, nullptr, licence});
        if (over(until)) return false;
    }
    return true;
}

std::size_t Database::record_at_locked(std::string_view path) const {
    return path_index_.find(path_key(path), [&](std::size_t i) { return records_[i].path == path; });
}
std::size_t Database::record_of_locked(AssetId id) const {
    return id_index_.find(id.value, [&](std::size_t i) { return records_[i].id == id; });
}

AssetRecord& Database::edit_record_locked(std::size_t at) {
    if (touched_records_.empty() || touched_records_.back() != at) touched_records_.push_back(static_cast<std::uint32_t>(at));
    return records_[at];
}

void Database::index_record_locked(std::size_t at, bool there) {
    const AssetRecord& r = records_[at];
    const auto put = [&](SharedIndex& index, std::uint64_t key) { if (there) index.add(key, at); else index.remove(key, at); };
    put(path_index_, path_key(r.path));
    put(id_index_, r.id.value);
    index_parts_locked(at, there);
#if defined(_WIN32) || defined(__APPLE__)
    put(folded_index_, path_key(folded_path(r.path)));
#endif
}

std::size_t Database::append_record_locked(AssetRecord r) {
    const std::size_t at = records_.size();
    records_.push_back(std::move(r));
    published_.push_back(nullptr);
    index_record_locked(at, true);
    (void)edit_record_locked(at);
    return at;
}

void Database::leave_import_locked(const AssetRecord& r) {
    const std::lock_guard ilock(inflight_mutex_);
    auto now = inflight_.find(r.id.value);
    if (now == inflight_.end() && !r.in_flight) return;
    for (const std::unique_ptr<Pending>& p : pending_) {
        if (p->id != r.id || p->record != r.path) continue;
        p->record.clear();
        if (now != inflight_.end() && now->second->counter == p->done) { inflight_.erase(now); now = inflight_.end(); }
    }
    touched_in_flight_.erase(r.id.value);
}

void Database::drop_record_locked(std::size_t at) {
    leave_import_locked(records_[at]);
    const std::size_t last = records_.size() - 1;
    index_record_locked(at, false);
    if (at != last) {
        index_record_locked(last, false);
        records_[at] = std::move(records_[last]);
        published_.set(at, published_[last]);
        index_record_locked(at, true);
        (void)edit_record_locked(at);
    }
    records_.pop_back();
    published_.pop_back();
    records_moved_ = true;
}

void Database::place_record_locked(std::size_t at, std::string path) {
    if (records_[at].in_flight) for (const std::unique_ptr<Pending>& p : pending_) if (p->id == records_[at].id && p->record == records_[at].path) p->record = path;
    index_record_locked(at, false);
    edit_record_locked(at).path = std::move(path);
    index_record_locked(at, true);
}
void Database::name_record_locked(std::size_t at, AssetId id) {
    index_record_locked(at, false);
    edit_record_locked(at).id = id;
    index_record_locked(at, true);
}

void Database::note_checked_locked(AssetId id, bool read) {
    if (checked_.contains(id.value) == read) return;
    if (read) checked_.add(id.value, 0); else checked_.remove(id.value, 0);
}

UnsurePending Database::pending_locked() const {
    UnsurePending out = moved_left_;
    for (const AssetRecord& r : records_) {
        if (r.stamp_settled || r.modified_ns < 0 || checked_.contains(r.id.value)) continue;
        ++out.count;
        out.bytes += r.size;
    }
    return out;
}

UnsurePending Database::unsure_pending() const {
    const std::shared_lock lock(records_mutex_);
    if (!platform::read_only_root(root_).empty()) return {};
    return pending_locked();
}

bool Database::read_only_content() const {
    return !platform::read_only_root(root_).empty() || (derivations_ != nullptr && derivations_->read_only());
}

std::int64_t Database::wall_now() const noexcept {
    const ClockSeam* s = seam_.load(std::memory_order_acquire);
    return s != nullptr && s->wall_ns != 0 ? s->wall_ns : platform::wall_ns();
}

std::int64_t Database::monotonic_now() const noexcept {
    const ClockSeam* s = seam_.load(std::memory_order_acquire);
    return s != nullptr && s->monotonic_ns != 0 ? s->monotonic_ns : platform::monotonic_ns();
}

bool Database::pass_clock(std::int64_t& out) const {
    const ClockSeam* s = seam_.load(std::memory_order_acquire);
    if (s != nullptr && s->volume_ns != 0) { out = s->volume_ns; return true; }
    probed_.store(true, std::memory_order_release);
    return volume_clock_ns(cache_dir(), out);
}

bool Database::settle_clock(std::int64_t& out) {
    const std::lock_guard lock(probe_mutex_);
    const std::int64_t wall = wall_now();
    const std::int64_t mono = monotonic_now();
    // a kept probe holds while the wall clock has not gone behind the moment it was taken, for at most 10 s
    if (kept_probe_valid_ && wall >= kept_probe_wall_ && mono - kept_probe_monotonic_ < 10'000'000'000) { out = kept_probe_; return true; }
    kept_probe_valid_ = pass_clock(kept_probe_);
    kept_probe_wall_ = wall;
    kept_probe_monotonic_ = mono;
    out = kept_probe_;
    return kept_probe_valid_;
}

void Database::report_future(const std::string& relative, std::int64_t modified_ns) {
    if (modified_ns <= wall_now() || !future_reported_.insert(relative).second) return;
    core::emit(core::Severity::Info, "assets", relative + " is stamped " + std::to_string(modified_ns) + " ns, in the future: read at every scan until its stamp is in the past");
}

SourceMatch Database::source_current(const AssetRecord& record, std::vector<std::uint8_t>* bytes_out, core::Sha256* hash_out, bool* read_out) {
    if (read_out != nullptr) *read_out = false;
    const std::string file = checked_file(record.path);
    if (file.empty()) return SourceMatch::Missing;
    if (read_only_content()) return source_matches(file, record, true, bytes_out, hash_out, read_out);
    platform::FileInfo fi;
    if (!platform::stat(file, fi)) return SourceMatch::Missing;
    const StampVerdict verdict = stamp_verdict(fi, record.size, record.modified_ns, record.stamp_settled, record.changed_ns);
    if (verdict == StampVerdict::Same) return SourceMatch::Same;
    if (verdict == StampVerdict::Differs) return SourceMatch::Differs;
    const std::int64_t wall = wall_now();
    std::int64_t clock = 0;
    const bool settled = wall > fi.modified_ns && wall - fi.modified_ns > kStampSettleNs && settle_clock(clock) && stamp_settles(fi.modified_ns, clock);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(file, bytes)) return SourceMatch::Differs;
    sources_read_.fetch_add(1, std::memory_order_acq_rel);
    const core::Sha256 hash = core::sha256(bytes);
    sources_hashed_.fetch_add(1, std::memory_order_acq_rel);
    if (read_out != nullptr) *read_out = true;
    if (hash_out != nullptr) *hash_out = hash;
    const bool same = hash == record.content_hash;
    if (bytes_out != nullptr) *bytes_out = std::move(bytes);
    if (!reader_announced_.exchange(true, std::memory_order_acq_rel)) {
        core::emit(core::Severity::Info, "assets", "sources are verified by content at bind (first " + record.path + "): the index does not vouch for their stamps");
    }
    if (same && settled) {
        const std::lock_guard vlock(verified_mutex_);
        verified_.push_back(Note{record.path, fi.size, fi.modified_ns, fi.changed_ns, hash});
    }
    return same ? SourceMatch::Same : SourceMatch::Differs;
}

std::size_t Database::verified_notes() const {
    const std::lock_guard vlock(verified_mutex_);
    return verified_.size();
}

bool Database::proves(const Note& n, const AssetRecord& r) noexcept {
    return (!r.stamp_settled || (n.changed_ns != 0 && r.changed_ns != n.changed_ns)) && r.size == n.size && r.modified_ns == n.modified_ns && r.content_hash == n.hash;
}

void Database::settle(AssetRecord& r, std::int64_t changed_ns) noexcept {
    r.stamp_settled = true;
    if (changed_ns != 0) r.changed_ns = changed_ns;
}

bool Database::hold_owner() {
    if (owner_lock_.held()) return true;
    if (read_only_content()) return false;
    if (!platform::is_directory(cache_dir()) && !platform::create_directories(cache_dir())) return false;
    return owner_lock_.acquire(platform::join(cache_dir(), "editor.lock"));
}

bool Database::save_settled() {
    if (read_only_content()) return false;
    std::vector<Note> notes;
    {
        const std::lock_guard vlock(verified_mutex_);
        notes = verified_;
    }
    if (notes.empty()) return false;
    // an editor holds the project's index: its own verify settles and saves, play writes nothing and does not wait
    if (!owner_lock_.held()) {
        platform::FileLock owner;
        bool busy = false;
        if (!owner.acquire(platform::join(cache_dir(), "editor.lock"), &busy) && busy) {
            core::emit(core::Severity::Info, "assets", "index: an editor holds the project, it settles the " + std::to_string(notes.size()) + " sources this run verified");
            return false;
        }
    }
    {
        const std::unique_lock lock(records_mutex_);
        for (const Note& n : notes) {
            const std::size_t at = record_at_locked(n.path);
            if (at == SharedIndex::npos) continue;
            if (proves(n, records_[at])) settle(edit_record_locked(at), n.changed_ns);
        }
        publish_touched_locked();
    }
    const std::lock_guard wlock(index_write_mutex_);
    platform::FileLock index_lock;
    if (!lock_index(index_lock, true)) return false;
    // the index as it is on disk now, as JSON only: marks are added, nothing else in it changes
    const std::string file = platform::join(cache_dir(), "index.json");
    std::string text;
    core::json::Value root;
    core::json::ParseError err;
    if (!platform::read_text(file, text) || !core::json::parse(text, root, err) || root.type() != core::json::Type::Object) return false;
    const core::json::Value* version = root.find("version");
    if (version != nullptr && (version->type() != core::json::Type::Int || version->as_int() > 2)) return false;
    std::unordered_map<std::string, const Note*> by_path;
    for (const Note& n : notes) by_path[n.path] = &n;
    std::size_t marked = 0;
    for (auto& [key, value] : root.as_object()) {
        if (key != "records" || value.type() != core::json::Type::Array) continue;
        for (core::json::Value& rec : value.as_array()) {
            if (rec.type() != core::json::Type::Object) continue;
            const core::json::Value* path = rec.find("path");
            const core::json::Value* size = rec.find("size");
            const core::json::Value* modified = rec.find("modified");
            const core::json::Value* hash = rec.find("hash");
            if (path == nullptr || size == nullptr || modified == nullptr || hash == nullptr || path->type() != core::json::Type::String || size->type() != core::json::Type::Int ||
                modified->type() != core::json::Type::Int || hash->type() != core::json::Type::String) continue;
            const auto it = by_path.find(path->as_string());
            if (it == by_path.end()) continue;
            const Note& n = *it->second;
            if (static_cast<std::uint64_t>(size->as_int()) != n.size || modified->as_int() != n.modified_ns || hash->as_string() != n.hash.hex()) continue;
            core::json::Object& fields = rec.as_object();
            bool new_mark = false;
            const auto put = [&](std::string_view field, core::json::Value to) {
                const auto at = std::find_if(fields.begin(), fields.end(), [&](const auto& f) { return f.first == field; });
                if (at == fields.end()) { fields.emplace_back(std::string(field), std::move(to)); new_mark = true; }
                else if (core::json::write(at->second) != core::json::write(to)) { at->second = std::move(to); new_mark = true; }
            };
            if (n.changed_ns != 0) put("changed", core::json::Value(n.changed_ns));
            put("settled", core::json::Value(true));
            if (new_mark) ++marked;
        }
    }
    // written or no longer matching, the notes this call took are done; a write that fails keeps them for the exit save
    const auto done = [&] {
        const std::lock_guard vlock(verified_mutex_);
        verified_.erase(verified_.begin(), verified_.begin() + static_cast<std::ptrdiff_t>(std::min(notes.size(), verified_.size())));
    };
    if (marked == 0) { done(); return false; }
    bool has_version = false;
    for (auto& [key, value] : root.as_object()) if (key == "version") { value = core::json::Value(2); has_version = true; }
    if (!has_version) root.as_object().emplace(root.as_object().begin(), "version", core::json::Value(2));
    if (!platform::write_text(file, core::json::write(root))) return false;
    done();
    core::emit(core::Severity::Info, "assets", "index: " + std::to_string(marked) + " sources settled");
    return true;
}

void Database::scan(ScanMode mode) {
    const ScanMode reads = mode == ScanMode::Stamps ? ScanMode::Unsure : mode;
    begin_scan(walker(reads)(), reads);
    while (true) {
        std::vector<std::shared_ptr<jobs::Counter>> waits;
        {
            const std::unique_lock poll_lock(poll_mutex_);
            const std::unique_lock lock(records_mutex_);
            if (jobs::started()) for (auto& p : pending_) waits.push_back(p->done);
            if (rebase_run_ != nullptr) waits.push_back(std::shared_ptr<jobs::Counter>(rebase_run_, &rebase_run_->done));
        }
        for (const auto& c : waits) if (!c->done()) {
            const core::LoadWait held("a scan finishing imports");
            jobs::wait(*c);
        }
        if (scan_ended()) return;
    }
}

void Database::begin_scan(Walk walk, ScanMode mode) {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    if (walk.named || walk.pass == pass_.load(std::memory_order_acquire)) (void)begin_pass_locked(std::move(walk), mode, false, kNoEnd);
    else (void)pass_locked(mode, false);
}

bool Database::begin_scan(Walk walk, ScanMode mode, std::int64_t budget_ns) {
    const std::int64_t until = end_after(budget_ns);
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    if (walk.pass != pass_.load(std::memory_order_acquire) || under_way_ != nullptr) return false;
    const bool mounts = walk.packages != packages_seen_;
    (void)begin_pass_locked(std::move(walk), mode, false, until);
    return !mounts && !manifest_waits_;
}

bool Database::scan_ended(std::int64_t budget_ns) {
    const std::int64_t until = end_after(budget_ns);
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    if (dropping_.load(std::memory_order_acquire)) return true;
    (void)go_on_locked(until);
    if (under_way_ != nullptr || !due_.empty() || !pending_.empty() || !rebases_.empty() || rebase_run_ != nullptr) return false;
    indexed_.store(true, std::memory_order_release);
    revision_.fetch_add(1, std::memory_order_release);
    return true;
}

void Database::retry(AssetId id) {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    const std::size_t at = record_of_locked(id);
    if (at == SharedIndex::npos || records_[at].in_flight) return;
    queue_import(at);
    if (!jobs::started()) { (void)apply_finished(); (void)step_rebase_locked(kNoEnd); }
    publish_touched_locked();
    say_open_locked();
}

std::string moved_path(std::span<const SourceMove> moves, std::string_view path) {
    for (const SourceMove& m : moves) {
        if (path == m.from) return m.to;
        if (path.size() > m.from.size() && path.starts_with(m.from) && path[m.from.size()] == '/') return m.to + std::string(path.substr(m.from.size()));
    }
    return std::string(path);
}

void Database::sources_moved(std::span<const SourceMove> given, bool back) {
    std::vector<SourceMove> moves(given.begin(), given.end());
    if (back) for (SourceMove& m : moves) std::swap(m.from, m.to);
    const auto stem = [](std::string_view path) { path = path.substr(path.rfind('/') + 1); return std::string(path.substr(0, path.rfind('.'))); };
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    drop_walk_locked();
    pass_.fetch_add(1, std::memory_order_release);  // a walk from before the moves finds the files at places they left
    std::vector<std::pair<AssetId, std::string>> entries;
    for (const ManifestEntry& e : manifest_.entries()) if (std::string to = moved_path(moves, e.path); to != e.path) entries.emplace_back(e.id, std::move(to));
    for (auto& [id, to] : entries) {
        ManifestEntry& e = *manifest_.find(id);
        const std::string was = sprite_subasset_name(stem(e.path)), now = sprite_subasset_name(stem(to));
        if (was != now && sprite_mode_of(&e.settings) == SpriteMode::Single) {
            // never imported under the name it leaves, nothing can refer to that name
            const bool known = std::ranges::any_of(e.subassets, [&](const SubAsset& x) { return x.name == was; });
            std::erase_if(e.aliases, [&](const SubAssetAlias& a) { return a.name == now && a.of == was; });
            for (SubAssetAlias& a : e.aliases) if (a.of == was) a.of = now;
            if (known && std::ranges::none_of(e.aliases, [&](const SubAssetAlias& a) { return a.name == was; })) e.aliases.push_back(SubAssetAlias{was, AssetId::sub(id, was), now});
        }
        manifest_.move(id, to);
        manifest_.touch(id);
    }
    for (std::size_t at = 0; at < records_.size(); ++at) {
        std::string to = moved_path(moves, records_[at].path);
        const bool moved = to != records_[at].path, renamed = moved && stem(to) != stem(records_[at].path);
        const bool reads = std::ranges::any_of(records_[at].dependencies, [&](const std::string& d) { return moved_path(moves, d) != d; });
        if (!moved && !reads) continue;
        AssetRecord& r = edit_record_locked(at);
        for (std::string& d : r.dependencies) d = moved_path(moves, d);
        if (moved) {
            place_record_locked(at, std::move(to));
            events_.push_back(ChangeEvent{ChangeEvent::Modified, r.id, r.path});
        }
        const Importer* imp = importer_for(r.path);
        const ManifestEntry* e = std::as_const(manifest_).find(r.id);
        std::map<std::string, std::optional<core::Sha256>> known;
        if (r.in_flight) touched_in_flight_.insert(r.id.value);  // its job reads the old place
        else if (imp != nullptr && (imp->path_in_key || settings_moved(project(), r, e, known) || (renamed && e != nullptr && sprite_mode_of(&e->settings) == SpriteMode::Single))) queue_import(at);
    }
    // the folders go along, so the list is right before the next walk
    std::vector<std::string> folders = *folders_;
    for (std::string& f : folders) f = moved_path(moves, f);
    std::sort(folders.begin(), folders.end());
    folders.erase(std::unique(folders.begin(), folders.end()), folders.end());
    if (folders != *folders_) { folders_ = std::make_shared<const std::vector<std::string>>(std::move(folders)); folders_revision_.fetch_add(1, std::memory_order_release); }
    manifest_touched_ = true;
    publish_touched_locked();
    revision_.fetch_add(1, std::memory_order_release);
}

std::vector<AssetId> Database::stale_of(const Manifest& manifest, const platform::ResolvedRoot& project) {
    Standing standing(project);
    std::vector<AssetId> out;
    for (const ManifestEntry& e : manifest.entries()) if (e.missing && !standing.holds(e.path)) out.push_back(e.id);
    return out;
}

std::vector<AssetId> Database::stale_entries() const { return stale_of(*manifest_snapshot(), project()); }

std::size_t Database::prune() {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    const std::vector<AssetId> gone = stale_of(manifest_, project());
    const std::size_t n = manifest_.remove(gone);
    for (const AssetId id : gone) clear_issues_locked(id);
    if (n > 0) publish_manifest_locked();
    return n;
}

std::vector<ManifestEntry> Database::take_entries(std::span<const AssetId> ids) {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    Standing standing(project());
    std::vector<ManifestEntry> out;
    for (const AssetId id : ids) {
        const ManifestEntry* e = std::as_const(manifest_).find(id);
        if (e == nullptr || e->settings.find("_package") != nullptr || standing.holds_one(e->path) || std::ranges::find(out, id, &ManifestEntry::id) != out.end()) continue;
        out.push_back(*e);
        clear_issues_locked(id);
    }
    std::vector<AssetId> gone;
    for (const ManifestEntry& e : out) gone.push_back(e.id);
    if (manifest_.remove(gone) > 0) publish_manifest_locked();
    return out;
}

void Database::put_entries(std::span<const ManifestEntry> entries) {
    const std::unique_lock poll_lock(poll_mutex_);
    const std::unique_lock lock(records_mutex_);
    bool changed = false;
    for (const ManifestEntry& e : entries) if (std::as_const(manifest_).find(e.id) == nullptr && manifest_.find_path(e.path) == nullptr) { (void)manifest_.add(e); changed = true; }
    if (changed) publish_manifest_locked();
}

}  // namespace jage::assets
