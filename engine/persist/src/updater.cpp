// Content patches: the origin, the hash cache, the updater and the patched content tree (manual 33).
#include "jage/persist/updater.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <span>
#include <utility>

#include "jage/assets/http.hpp"
#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/mount_preview.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/time.hpp"

namespace jage::persist {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

bool hash_of(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        unsigned v = 0;
        if (std::sscanf(std::string(hex.substr(i * 2, 2)).c_str(), "%2x", &v) != 1) return false;
        out.bytes[i] = static_cast<std::uint8_t>(v);
    }
    return true;
}

bool is_url(std::string_view s) { return s.starts_with("http://") || s.starts_with("https://"); }

std::string origin_path(std::string_view origin, std::string_view file) {
    if (is_url(origin)) return std::string(origin) + (origin.ends_with("/") ? "" : "/") + std::string(file);
    return platform::join(origin, file);
}

bool list_folder(const std::string& root, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> list;
    const std::string dir = rel.empty() ? root : platform::join(root, rel);
    if (!platform::list_if_there(dir, list)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : list) {
        if (f.name.starts_with(".")) continue;
        const std::string p = rel.empty() ? f.name : rel + "/" + f.name;
        if (!f.directory) out.push_back(p);
        else if (p != "cache" && p != "builds" && !list_folder(root, p, out, error)) return false;
    }
    return true;
}

std::string table_hash(const std::map<std::string, ContentEntry>& t) {
    core::Sha256Stream h;
    for (const auto& [path, e] : t) {
        h.update(path);
        h.update(e.hash.hex());
    }
    return h.finish().hex();
}

// The kept release lives in applied/<sequence>-<hash>/ and applied/current names it, so a switch is one atomic rename; a cache from before keeps its files in applied/.
std::string kept_folder(const std::string& cache) {
    const std::string applied = platform::join(cache, "applied");
    std::string name;
    if (!platform::read_text(platform::join(applied, "current"), name)) return applied;
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
    if (name.empty() || name.find_first_not_of("0123456789abcdef-") != std::string::npos) return applied;
    return platform::join(applied, name);
}

bool read_table(const Value& manifest, std::map<std::string, ContentEntry>& out, std::string& error) {
    const Value* content = manifest.find("content");
    if (content == nullptr || content->type() != core::json::Type::Array) { error = "the manifest has no content table"; return false; }
    out.clear();
    for (const Value& f : content->as_array()) {
        ContentEntry e;
        const Value* p = f.find("path");
        const Value* h = f.find("hash");
        std::string why;
        if (p == nullptr || h == nullptr || !hash_of(h->as_string(), e.hash) || !platform::fold_relative(p->as_string(), e.path, why)) { error = "the manifest's content table lists an entry badly"; return false; }
        if (const Value* s = f.find("size")) e.size = static_cast<std::uint64_t>(s->as_int());
        out[e.path] = e;
    }
    return true;
}

std::string identity_of(const Value& m, std::string_view key) {
    const Value* id = m.find("identity");
    const Value* v = id != nullptr ? id->find(key) : nullptr;
    return v != nullptr ? (v->type() == core::json::Type::String ? v->as_string() : std::to_string(v->as_int())) : std::string();
}

// The patched content table over a base: changed packages from the hash cache, the rest from the base below the same root.
struct PatchedTree final : platform::MountedTree {
    std::map<std::string, ContentEntry> table;
    std::map<std::string, ContentEntry> base;
    std::map<std::string, std::vector<platform::FileInfo>> dirs;
    std::shared_ptr<const platform::MountedTree> below;  // the built game's mount; null over a project folder
    std::string root;
    const HashCache* cache = nullptr;

    void add(const std::string& path, std::uint64_t size, bool directory) {
        const std::size_t slash = path.rfind('/');
        const std::string parent = slash == std::string::npos ? std::string() : path.substr(0, slash);
        platform::FileInfo info;
        info.name = path.substr(slash == std::string::npos ? 0 : slash + 1);
        info.size = size;
        info.directory = directory;
        // a folder seen the first time enters its own parent's listing too
        const bool fresh = !dirs.contains(parent);
        auto& list = dirs[parent];
        if (std::none_of(list.begin(), list.end(), [&](const platform::FileInfo& f) { return f.name == info.name; })) list.push_back(info);
        if (!parent.empty() && fresh) add(parent, 0, true);
    }
    void build() {
        dirs[""];
        for (const auto& [p, e] : table) add(p, e.size, false);
        for (auto& [d, list] : dirs) std::sort(list.begin(), list.end(), [](const platform::FileInfo& a, const platform::FileInfo& b) { return a.name < b.name; });
    }
    bool read(std::string_view relative, std::vector<std::uint8_t>& out) const override {
        const auto it = table.find(std::string(relative));
        if (it == table.end()) return below != nullptr && relative == "cache/index.json" && below->read(relative, out);
        if (const auto b = base.find(it->first); b != base.end() && b->second.hash == it->second.hash)
            return below != nullptr ? below->read(relative, out) : platform::read_disk_file(platform::join(root, relative), out);
        return cache->get(it->second.hash, out);
    }
    bool stat(std::string_view relative, platform::FileInfo& out) const override {
        out = platform::FileInfo{};
        if (const auto it = table.find(std::string(relative)); it != table.end()) { out.size = it->second.size; return true; }
        if (dirs.contains(std::string(relative))) { out.directory = true; return true; }
        return below != nullptr && relative == "cache/index.json" && below->stat(relative, out);
    }
    bool list(std::string_view relative, std::vector<platform::FileInfo>& out) const override {
        const auto it = dirs.find(std::string(relative));
        if (it == dirs.end()) return false;
        out = it->second;
        return true;
    }
};

}  // namespace

struct StagedRelease::Impl {
    std::map<std::string, ContentEntry> table;
    std::map<std::string, std::uint64_t, std::less<>> since;
    std::shared_ptr<PatchedTree> tree;
    std::shared_ptr<const platform::MountedTree> retired_tree;
    core::json::Value manifest;
    std::string content;
};

bool fetch_url(std::string_view url, std::vector<std::uint8_t>& out, std::string& error, std::uint64_t max_bytes) {
    JAGE_PROFILE_ZONE("persist.fetch", "persist");
    const std::string too_large = std::string(url) + " is larger than the manifest says (" + std::to_string(max_bytes) + " bytes)";
    if (!is_url(url)) {
        platform::FileInfo info;
        if (platform::stat(url, info) && info.size > max_bytes) { error = too_large; return false; }
        if (!platform::read_file(url, out)) { error = "cannot read " + std::string(url); return false; }
        return true;
    }
    assets::http::Response r;
    assets::http::Options o;
    o.timeout_ms = 30000;
    o.max_response_bytes = max_bytes;
    if (!assets::http::request("GET", url, {}, r, o)) { error = r.content_length > max_bytes ? too_large : "no answer from " + std::string(url) + assets::http::https_lack(url, r.status); return false; }
    if (r.status != 200) { error = std::string(url) + " answered " + std::to_string(r.status); return false; }
    out = std::move(r.body);
    return true;
}

std::string HashCache::path_of(const core::Sha256& h) const {
    const std::string hex = h.hex();
    return platform::join(platform::join(dir_, hex.substr(0, 2)), hex);
}

bool HashCache::has(const core::Sha256& hash) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, dir_, platform::EngineFolderOnly{});
    return platform::exists(path_of(hash));
}

bool HashCache::get(const core::Sha256& hash, std::vector<std::uint8_t>& out) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, dir_, platform::EngineFolderOnly{});
    if (!platform::read_file(path_of(hash), out)) return false;
    if (core::sha256(out) == hash) return true;
    core::emit(core::Severity::Error, "persist", "the cached package " + hash.hex() + " is damaged and was removed");
    (void)platform::remove_file(path_of(hash));
    out.clear();
    return false;
}

bool HashCache::put(const core::Sha256& hash, std::span<const std::uint8_t> bytes, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, dir_, platform::EngineFolderOnly{});
    if (!(core::sha256(bytes) == hash)) { error = "a package does not match its hash " + hash.hex(); return false; }
    const std::string p = path_of(hash);
    if (!platform::create_directories(std::string(platform::parent_path(p))) || !platform::write_file(p, bytes)) { error = "cannot write " + p; return false; }
    return true;
}

std::uint64_t HashCache::prune(const std::vector<core::Sha256>& keep) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, dir_, platform::EngineFolderOnly{});
    std::set<std::string> k;
    for (const core::Sha256& h : keep) k.insert(h.hex());
    std::uint64_t freed = 0;
    std::vector<platform::FileInfo> top;
    if (!platform::list_directory(dir_, top)) return 0;
    for (const platform::FileInfo& d : top) {
        if (!d.directory || d.name.size() != 2) continue;
        std::vector<platform::FileInfo> files;
        if (!platform::list_directory(platform::join(dir_, d.name), files)) continue;
        for (const platform::FileInfo& f : files)
            if (!k.contains(f.name) && platform::remove_file(platform::join(platform::join(dir_, d.name), f.name))) freed += f.size;
    }
    return freed;
}

std::uint64_t HashCache::bytes() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, dir_, platform::EngineFolderOnly{});
    std::uint64_t n = 0;
    std::vector<platform::FileInfo> top;
    if (!platform::list_directory(dir_, top)) return 0;
    for (const platform::FileInfo& d : top) {
        std::vector<platform::FileInfo> files;
        if (d.directory && platform::list_directory(platform::join(dir_, d.name), files)) for (const platform::FileInfo& f : files) n += f.size;
    }
    return n;
}

Updater::Updater(UpdaterOptions options) : options_(std::move(options)), cache_(options_.cache) {}

Updater::~Updater() {
    if (mounted_) platform::unmount(options_.content_root);
}

bool Updater::load_base(std::string& error) {
    if (loaded_) return true;
    std::vector<std::uint8_t> bytes;
    std::string sig;
    if (platform::read_file(platform::join(options_.base, "manifest.json"), bytes) && platform::read_text(platform::join(options_.base, "manifest.sig"), sig)) {
        while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r')) sig.pop_back();
        if (!build::verify_signature(options_.trusted_key, bytes, sig)) { error = "the running build's manifest does not verify"; return false; }
        Value m;
        core::json::ParseError pe;
        if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), m, pe)) { error = "manifest.json: " + pe.message; return false; }
        if (!read_table(m, base_, error)) return false;
        current_manifest_ = m;
        base_build_ = identity_of(m, "build");
        base_runtime_ = identity_of(m, "runtime");
        base_code_ = identity_of(m, "code");
        base_platform_ = identity_of(m, "platform");
        current_sequence_ = static_cast<std::uint64_t>(std::strtoull(identity_of(m, "sequence").c_str(), nullptr, 10));
        base_sequence_ = current_sequence_;
    } else {
        std::vector<std::string> files;
        if (!list_folder(options_.base, "", files, error)) return false;
        for (const std::string& f : files) {
            std::vector<std::uint8_t> b;
            if (!platform::read_disk_file(platform::join(options_.base, f), b)) { error = "cannot read " + f; return false; }
            base_[f] = ContentEntry{f, core::sha256(b), b.size()};
        }
        base_build_ = "folder";
    }
    current_ = base_;
    for (const auto& [path, e] : base_) since_[path] = base_sequence_;
    current_build_ = base_build_;
    current_content_ = table_hash(current_);
    loaded_ = true;
    return true;
}

std::uint64_t Updater::since(std::string_view path) const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    const auto it = since_.find(path);
    return it != since_.end() ? it->second : 0;
}

bool store_patches_content(std::string_view platform) noexcept {
    if constexpr (core::platform_descriptor::kStorePatchesContent) {
        if (platform.empty() || platform == core::platform_descriptor::kName) return true;
    }
    const core::json::Value* v = platform::platform_data_member("store_patches_content", platform);
    if (v == nullptr) return false;
    if (v->type() == core::json::Type::Bool) return v->as_bool();
    core::emit(core::Severity::Error, "persist", "the platform data's store_patches_content of " + std::string(platform) + " is not true or false: its content updates are refused");
    return true;
}

std::string Updater::store_refusal(const Value* update) const {
    const std::string to = update != nullptr ? identity_of(*update, "platform") : std::string();
    if (!base_platform_.empty() && !to.empty() && to != base_platform_) return "the update is signed for " + to + ", the running build for " + base_platform_ + ": the manifest is refused";
    const auto in_tree = [](std::string_view p) {
        for (const platform::PlatformId id : {platform::PlatformId::MacOS, platform::PlatformId::Windows, platform::PlatformId::Linux, platform::PlatformId::IOS, platform::PlatformId::Android})
            if (platform::platform_name(id) == p) return true;
        return false;
    };
    for (const std::string& p : {base_platform_, to})
        if (!p.empty() && p != core::platform_descriptor::kName && !in_tree(p) && platform::platform_data_member("store_patches_content", p) == nullptr)
            return "the signed platform " + p + " is unknown here, so its store's policy cannot be asked (its platform data names it): the manifest is refused";
    if (!base_platform_.empty() && store_patches_content(base_platform_))
        return "content on " + base_platform_ + ", the running build's signed platform, ships through the platform's patch: the manifest is refused";
    if (!to.empty() && store_patches_content(to)) return "content on " + to + ", the update's signed platform, ships through the platform's patch: the manifest is refused";
    if (store_patches_content(options_.platform))
        return "content on " + (options_.platform.empty() ? std::string(core::platform_descriptor::kName) : options_.platform) + " ships through the platform's patch: the manifest is refused at the origin";
    return {};
}

bool Updater::verified(const UpdatePlan& plan, Value& out, std::string& error) const {
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(plan.manifest_text.data()), plan.manifest_text.size());
    if (!build::verify_signature(options_.trusted_key, bytes, plan.signature)) { error = "the plan's manifest does not verify against the trusted key"; return false; }
    core::json::ParseError pe;
    if (!core::json::parse(plan.manifest_text, out, pe)) { error = "the plan's manifest: " + pe.message; return false; }
    return true;
}

std::string Updater::world_version() const {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    return current_content_;
}

bool Updater::check(std::string_view origin, UpdatePlan& plan, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.check", "persist");
    if (!load_base(error)) return false;
    if (std::string why = store_refusal(nullptr); !why.empty()) { error = std::move(why); return false; }
    plan = UpdatePlan{};
    plan.origin = std::string(origin);
    plan.from_build = current_build_;
    std::vector<std::uint8_t> bytes, sig;
    if (!fetch_url(origin_path(origin, "manifest.json"), bytes, error) || !fetch_url(origin_path(origin, "manifest.sig"), sig, error)) return false;
    std::string sig_text(sig.begin(), sig.end());
    while (!sig_text.empty() && (sig_text.back() == '\n' || sig_text.back() == '\r')) sig_text.pop_back();
    if (!build::verify_signature(options_.trusted_key, bytes, sig_text)) { error = "the origin's manifest does not verify against the trusted key"; return false; }
    core::json::ParseError pe;
    plan.manifest_text.assign(bytes.begin(), bytes.end());
    plan.signature = sig_text;
    if (!core::json::parse(plan.manifest_text, plan.manifest, pe)) { error = "the origin's manifest: " + pe.message; return false; }
    if (std::string why = store_refusal(&plan.manifest); !why.empty()) { error = std::move(why); return false; }
    plan.to_build = identity_of(plan.manifest, "build");
    plan.sequence = static_cast<std::uint64_t>(std::strtoull(identity_of(plan.manifest, "sequence").c_str(), nullptr, 10));
    if (identity_of(plan.manifest, "runtime") != base_runtime_ || identity_of(plan.manifest, "code") != base_code_) { error = "the origin's build changes the engine runtime or the game code: that is a build patch through the store, with a restart"; return false; }
    if (plan.sequence < current_sequence_) { error = "the origin's release " + std::to_string(plan.sequence) + " is older than the running " + std::to_string(current_sequence_); return false; }
    std::map<std::string, ContentEntry> next;
    if (!read_table(plan.manifest, next, error)) return false;
    if (plan.to_build == current_build_) { plan.up_to_date = true; return true; }
    std::set<std::string> want;
    for (const auto& [path, e] : next) {
        const auto cur = current_.find(path);
        if (cur == current_.end()) plan.added.push_back(path);
        else if (!(cur->second.hash == e.hash)) plan.changed.push_back(path);
        const auto b = base_.find(path);
        const bool in_base = b != base_.end() && b->second.hash == e.hash;
        if (!in_base && !cache_.has(e.hash) && want.insert(e.hash.hex()).second) {
            plan.fetch.push_back(e.hash);
            plan.fetch_size.push_back(e.size);
            plan.fetch_bytes += e.size;
        }
    }
    for (const auto& [path, e] : current_) if (!next.contains(path)) plan.removed.push_back(path);
    return true;
}

bool Updater::download(UpdatePlan& plan, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.download", "persist");
    Value manifest;
    if (!load_base(error) || !verified(plan, manifest, error)) return false;
    if (std::string why = store_refusal(&manifest); !why.empty()) { error = std::move(why); return false; }
    for (std::size_t i = 0; i < plan.fetch.size(); ++i) {
        if (cancel_ != nullptr && cancel_->load(std::memory_order_relaxed)) { error = "the download was cancelled"; return false; }
        const std::string hex = plan.fetch[i].hex();
        std::vector<std::uint8_t> bytes;
        const std::uint64_t size = i < plan.fetch_size.size() ? plan.fetch_size[i] : 0;
        if (!fetch_url(origin_path(plan.origin, "packages/" + hex.substr(0, 2) + "/" + hex), bytes, error, size)) return false;
        if (!cache_.put(plan.fetch[i], bytes, error)) return false;
    }
    plan.fetch.clear();
    plan.fetch_size.clear();
    return true;
}

bool Updater::stage(const UpdatePlan& plan, StagedRelease& out, std::string& error, const std::function<bool()>& prepare) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.stage", "persist");
    out = StagedRelease{};
    Value manifest;
    if (!load_base(error) || !verified(plan, manifest, error)) return false;
    if (std::string why = store_refusal(&manifest); !why.empty()) { error = std::move(why); return false; }
    if (plan.up_to_date) return true;
    auto staged = std::make_shared<StagedRelease::Impl>();
    std::map<std::string, ContentEntry>& next = staged->table;
    if (!read_table(manifest, next, error)) return false;
    for (const auto& [path, e] : next) {
        const auto b = base_.find(path);
        if ((b == base_.end() || !(b->second.hash == e.hash)) && !cache_.has(e.hash)) { error = "package " + e.hash.hex() + " of " + path + " is not downloaded"; return false; }
    }
    auto tree = std::make_shared<PatchedTree>();
    tree->table = next;
    tree->base = base_;
    tree->root = platform::normalize(options_.content_root);
    tree->cache = &cache_;
    if (!mounted_) {
        if (platform::detail::MountHit hit = platform::detail::mounted(platform::join(tree->root, "x")); hit && hit.relative == "x") tree->below = hit.tree;
    } else if (platform::detail::MountHit hit = platform::detail::mounted(platform::join(tree->root, "x")); hit && hit.tree == mounted_tree_) {
        tree->below = below_;
    }
    // each path's release: kept when its package stays, else the record of a resumed release when it names this package
    const std::string applied = platform::join(options_.cache, "applied");
    Value prior;
    {
        std::string text;
        core::json::ParseError pe;
        if (!platform::read_text(platform::join(kept_folder(options_.cache), "since.json"), text) || !core::json::parse(text, prior, pe)) prior = Value();
    }
    const Value* prior_paths = prior.find("paths");
    std::map<std::string, std::uint64_t, std::less<>>& since = staged->since;
    Object record;
    for (const auto& [path, e] : next) {
        std::uint64_t at = plan.sequence;
        if (const auto cur = current_.find(path); cur != current_.end() && cur->second.hash == e.hash) at = this->since(path);
        else if (const Value* r = prior_paths != nullptr ? prior_paths->find(path) : nullptr; r != nullptr && r->find("hash") != nullptr && r->find("hash")->as_string() == e.hash.hex()) {
            const std::int64_t s = r->find("since") != nullptr ? r->find("since")->as_int() : 0;
            if (s > 0 && static_cast<std::uint64_t>(s) <= plan.sequence) at = static_cast<std::uint64_t>(s);
        }
        since[path] = at;
        record.emplace_back(path, Value(Object{{"since", Value(at)}, {"hash", Value(e.hash.hex())}}));
    }
    tree->build();
    if (prepare) {
        platform::detail::MountPreview preview(tree->root, tree);
        if (!prepare()) {
            if (error.empty()) error = "the staged content was refused";
            return false;
        }
    }
    // kept for a restart before it runs: the release's folder is whole before current names it, so a kill at any step leaves this release or the one before
    const std::string name = std::to_string(plan.sequence) + "-" + core::sha256(std::span(reinterpret_cast<const std::uint8_t*>(plan.manifest_text.data()), plan.manifest_text.size())).hex().substr(0, 16);
    const std::string folder = platform::join(applied, name);
    const auto step = [this] { return !options_.after_step || options_.after_step(); };
    if (!platform::create_directories(folder) || !platform::sync_directory(applied) || !platform::write_text(platform::join(folder, "manifest.json"), plan.manifest_text) || !step() ||
        !platform::write_text(platform::join(folder, "manifest.sig"), plan.signature + "\n") || !step() ||
        !platform::write_text(platform::join(folder, "since.json"), core::json::write(Value(Object{{"sequence", Value(plan.sequence)}, {"paths", Value(std::move(record))}}))) || !step() ||
        !platform::sync_directory(folder) || !platform::write_text(platform::join(applied, "current"), name + "\n") || !platform::sync_directory(applied) || !step()) {
        error = "cannot record the applied patch in " + options_.cache;
        return false;
    }
    staged->tree = std::move(tree);
    staged->content = table_hash(next);
    staged->manifest = std::move(manifest);
    out.plan = plan;
    out.name = name;
    out.impl = std::move(staged);
    return true;
}

void Updater::activate(StagedRelease&& staged) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.activate", "persist");
    if (!staged.valid()) return;
    std::shared_ptr<StagedRelease::Impl> s = std::move(staged.impl);
    if (!mounted_) below_ = s->tree->below;
    if (options_.mount) {
        platform::mount(s->tree->root, s->tree);
        s->retired_tree = std::exchange(mounted_tree_, s->tree);
        mounted_ = true;
    }
    // the replaced table, since map, manifest and tree stay in the staged release until sweep frees them off the frame
    current_.swap(s->table);
    since_.swap(s->since);
    current_content_.swap(s->content);
    std::swap(current_manifest_, s->manifest);
    current_build_ = std::move(staged.plan.to_build);
    current_sequence_ = staged.plan.sequence;
    current_name_ = std::move(staged.name);
    retired_ = std::move(s);
}

void Updater::sweep() {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.sweep", "persist");
    retired_.reset();
    if (current_name_.empty()) return;
    // the running release and the one `current` names on disk stay with their packages: a newer staged one is the kept one
    const std::string applied = platform::join(options_.cache, "applied");
    std::vector<core::Sha256> keep;
    keep.reserve(current_.size());
    for (const auto& [p, e] : current_) keep.push_back(e.hash);
    std::string named;
    if (const std::string folder = kept_folder(options_.cache); folder != applied) {
        named = std::string(platform::file_name(folder));
        std::string text, why;
        Value m;
        core::json::ParseError pe;
        std::map<std::string, ContentEntry> table;
        if (named != current_name_ && platform::read_text(platform::join(folder, "manifest.json"), text) && core::json::parse(text, m, pe) && read_table(m, table, why))
            for (const auto& [p, e] : table) keep.push_back(e.hash);
    }
    std::vector<platform::FileInfo> kept;
    if (platform::list_directory(applied, kept))
        for (const platform::FileInfo& f : kept) {
            if (f.name == "current" || f.name == current_name_ || f.name == named) continue;
            const std::string p = platform::join(applied, f.name);
            (void)(f.directory ? platform::remove_directory(p) : platform::remove_file(p));
        }
    (void)cache_.prune(keep);
}

bool Updater::apply(const UpdatePlan& plan, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    JAGE_PROFILE_ZONE("persist.update.apply", "persist");
    StagedRelease staged;
    if (!stage(plan, staged, error)) return false;
    if (!staged.valid()) return true;
    activate(std::move(staged));
    sweep();
    return true;
}

bool Updater::read(std::string_view path, std::vector<std::uint8_t>& out, bool& from_base, std::string& error) const {
    from_base = false;
    const auto it = current_.find(std::string(path));
    if (it == current_.end()) { error = "no " + std::string(path) + " in the running content table"; return false; }
    if (const auto b = base_.find(it->first); b != base_.end() && b->second.hash == it->second.hash) { from_base = true; return false; }
    if (cache_.get(it->second.hash, out)) return true;
    error = "the package of " + std::string(path) + " is not in the hash cache";
    return false;
}

bool Updater::read_base(std::string_view path, std::vector<std::uint8_t>& out) const {
    if (!mounted_) return platform::read_file(platform::join(options_.content_root, path), out);
    if (below_ != nullptr) return below_->read(path, out);
    return platform::read_disk_file(platform::join(platform::normalize(options_.content_root), path), out);
}

bool Updater::read_planned(const UpdatePlan& plan, std::string_view path, std::vector<std::uint8_t>& out, bool& from_base, std::string& error) const {
    from_base = false;
    std::map<std::string, ContentEntry> next;
    if (!read_table(plan.manifest, next, error)) return false;
    const auto it = next.find(std::string(path));
    if (it == next.end()) { error = "no " + std::string(path) + " in release " + std::to_string(plan.sequence); return false; }
    if (const auto b = base_.find(it->first); b != base_.end() && b->second.hash == it->second.hash) { from_base = true; return false; }
    if (cache_.get(it->second.hash, out)) return true;
    error = "the package of " + std::string(path) + " in release " + std::to_string(plan.sequence) + " is not downloaded";
    return false;
}

bool Updater::recover(std::string_view origin, UpdatePlan& plan, ResumeReport& report, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    report = ResumeReport{};
    if (!load_base(error)) return false;
    const std::string applied = kept_folder(options_.cache);
    if (!platform::exists(platform::join(applied, "manifest.json"))) return false;
    report.applied = true;
    {
        // a running build that replaced the kept patch (another runtime or code, a later release, the same build) supersedes it
        std::vector<std::uint8_t> bytes;
        std::string sig;
        Value m;
        core::json::ParseError pe;
        if (!platform::read_file(platform::join(applied, "manifest.json"), bytes) || !platform::read_text(platform::join(applied, "manifest.sig"), sig)) { error = "the patch kept in " + applied + " is incomplete"; return false; }
        while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r')) sig.pop_back();
        if (!build::verify_signature(options_.trusted_key, bytes, sig)) { error = "the patch kept in " + applied + " does not verify against the trusted key"; return false; }
        if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), m, pe)) { error = "the patch kept in " + applied + ": " + pe.message; return false; }
        report.sequence = static_cast<std::uint64_t>(std::strtoull(identity_of(m, "sequence").c_str(), nullptr, 10));
        const bool other_code = identity_of(m, "runtime") != base_runtime_ || identity_of(m, "code") != base_code_;
        if (base_build_ != "folder" && (other_code || report.sequence < base_sequence_ || identity_of(m, "build") == base_build_)) {
            core::emit(core::Severity::Info, "persist", "the patch kept in " + applied + " (release " + std::to_string(report.sequence) + ") is dropped: the running build " +
                                                         (other_code ? std::string("has another runtime or code") : "is release " + std::to_string(base_sequence_) + (identity_of(m, "build") == base_build_ ? ", the same build" : ", a later one")));
            (void)platform::remove_directory(platform::join(options_.cache, "applied"));
            report = ResumeReport{};
            return false;
        }
    }
    if (!check(applied, plan, error)) { error = "the applied patch in " + applied + ": " + error; return false; }
    report.sequence = plan.sequence;
    report.missing = static_cast<std::uint32_t>(plan.fetch.size());
    std::map<std::string, ContentEntry> next;
    if (!read_table(plan.manifest, next, error)) return false;
    const std::int64_t t0 = platform::monotonic_ns();
    std::set<std::string> listed;
    for (const core::Sha256& h : plan.fetch) listed.insert(h.hex());
    for (const auto& [path, e] : next) {
        const auto b = base_.find(path);
        if ((b != base_.end() && b->second.hash == e.hash) || listed.contains(e.hash.hex())) continue;
        listed.insert(e.hash.hex());
        std::vector<std::uint8_t> bytes;
        if (cache_.get(e.hash, bytes)) {
            ++report.verified;
            report.verified_bytes += bytes.size();
            continue;
        }
        ++report.damaged;
        plan.fetch.push_back(e.hash);
        plan.fetch_size.push_back(e.size);
        plan.fetch_bytes += e.size;
    }
    report.verify_ns = platform::monotonic_ns() - t0;
    plan.origin = std::string(origin);
    if (!plan.fetch.empty() && origin.empty()) {
        error = "release " + std::to_string(plan.sequence) + " lacks " + std::to_string(plan.fetch.size()) + " packages in " + options_.cache + " (" + std::to_string(report.damaged) + " damaged, " +
                std::to_string(report.missing) + " missing) and no origin is named to fetch them from";
        return false;
    }
    return true;
}

bool Updater::resume(std::string_view origin, ResumeReport& report, std::string& error) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Content, options_.cache, platform::EngineFolderOnly{});
    UpdatePlan plan;
    if (!recover(origin, plan, report, error)) return false;
    const std::size_t want = plan.fetch.size();
    const std::uint64_t bytes = plan.fetch_bytes;
    if (want != 0 && !download(plan, error)) {
        error = "release " + std::to_string(report.sequence) + ": " + std::to_string(want) + " damaged or missing cached packages could not be fetched again from " + std::string(origin) + ": " + error;
        return false;
    }
    report.refetched = static_cast<std::uint32_t>(want);
    report.refetched_bytes = want != 0 ? bytes : 0;
    return apply(plan, error);
}

}  // namespace jage::persist
