// cache/recovery/kept (manual 14, "File transactions"): the entries, their order and the one cleaning rule.
#include "jage/editor/kept_store.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Type;
using core::json::Value;

bool read_object(const std::string& file, Value& out) {
    std::string text;
    core::json::ParseError error;
    return platform::read_text(file, text) && core::json::parse(text, out, error) && out.type() == Type::Object;
}
constexpr std::string_view kHold = "hold-";

std::string text_of(const Value& v, std::string_view key) { const Value* x = v.find(key); return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); }
std::uint64_t folder_bytes(const std::string& folder) {
    std::uint64_t sum = 0;
    std::vector<platform::FileInfo> all;
    (void)platform::list_directory(folder, all);
    for (const platform::FileInfo& f : all) if (!f.link) sum += f.directory ? folder_bytes(platform::join(folder, f.name)) : f.size;
    return sum;
}
}  // namespace

struct KeptStore::Owner {
    struct Stores {
        std::mutex mutex;
        std::map<std::string, std::weak_ptr<Owner>, std::less<>> by_folder;
    };
    static Stores& stores() { static auto* const all = new Stores; return *all; }
    std::mutex mutex;
    std::map<std::string, int, std::less<>> holds;
    std::string name, file;
    platform::FileLock lock;

    ~Owner() {
        if (!lock.held()) return;
        lock.release();
        (void)platform::remove_file(file);
    }

    void open(const std::string& folder) {
        if (!name.empty()) return;
        name = std::to_string(platform::current_process_id()) + "-" + std::to_string(platform::wall_ns());
        const std::string dir = platform::join(folder, "owners");
        file = platform::join(dir, name + ".lock");
        if (platform::create_directories(dir)) (void)lock.acquire(file);
    }
};

KeptStore::KeptStore(std::string folder) : folder_(std::move(folder)) {
    auto& all = Owner::stores();
    const std::lock_guard lock(all.mutex);
    if (const auto it = all.by_folder.find(folder_); it != all.by_folder.end()) owner_ = it->second.lock();
    if (owner_ == nullptr) {
        std::erase_if(all.by_folder, [](const auto& entry) { return entry.second.expired(); });
        owner_ = std::make_shared<Owner>();
        all.by_folder.emplace(folder_, owner_);
    }
}

std::string KeptStore::path(std::string_view id) const { return platform::join(folder_, id); }

std::string KeptStore::owner() const {
    const std::lock_guard lock(owner_->mutex);
    owner_->open(folder_);
    return owner_->name;
}
bool KeptStore::alive(std::string_view name) const {
    if (name.empty()) return false;
    { const std::lock_guard lock(owner_->mutex); if (name == owner_->name) return true; }
    const std::string file = platform::join(platform::join(folder_, "owners"), std::string(name) + ".lock");
    if (!platform::exists(file)) return false;
    platform::FileLock lock;
    if (!lock.acquire(file)) return true;  // held, or nobody can say
    lock.release();
    (void)platform::remove_file(file);
    return false;
}

void KeptStore::hold(std::string_view id) const {
    const std::lock_guard lock(owner_->mutex);
    owner_->open(folder_);
    if (++owner_->holds[std::string(id)] == 1) (void)platform::create_exclusive(platform::join(path(id), std::string(kHold) + owner_->name), {}, nullptr, false);
}
void KeptStore::release(std::string_view id) const {
    const std::lock_guard lock(owner_->mutex);
    const auto it = owner_->holds.find(id);
    if (it == owner_->holds.end() || --it->second != 0) return;
    owner_->holds.erase(it);
    (void)platform::remove_file(platform::join(path(id), std::string(kHold) + owner_->name));
}

std::uint64_t KeptStore::held_bytes() const {
    std::uint64_t sum = 0;
    const std::lock_guard lock(owner_->mutex);
    for (const KeptEntry& e : list()) if (owner_->holds.contains(e.id)) sum += e.bytes;
    return sum;
}
void KeptStore::forget_process() {
    auto& all = Owner::stores();
    const std::lock_guard lock(all.mutex);
    for (const auto& entry : all.by_folder) if (const auto o = entry.second.lock()) {
        const std::lock_guard guard(o->mutex);
        o->lock.release();
        o->name.clear();
        o->holds.clear();
    }
}

namespace { const char* mark_folder(KeptStore::Mark m) { return m == KeptStore::Mark::Open ? "open" : "stuck"; } }
bool KeptStore::mark(std::string_view id, Mark as) const {
    const std::string at = platform::join(folder_, mark_folder(as));
    return platform::create_directories(at) && platform::write_text(platform::join(at, id), "") && platform::sync_directory(at) && platform::sync_directory(folder_);
}
bool KeptStore::unmark(std::string_view id) const {
    bool ok = true;
    for (const Mark m : {Mark::Open, Mark::Stuck})
        if (const std::string at = platform::join(folder_, mark_folder(m)), file = platform::join(at, id); platform::exists(file)) { ok = platform::remove_file(file) && ok; (void)platform::sync_directory(at); }
    return ok && platform::is_directory(folder_);
}
std::vector<std::string> KeptStore::marked(Mark as, bool* whole) const {
    std::vector<std::string> out;
    std::vector<platform::FileInfo> all;
    const bool read = platform::list_if_there(platform::join(folder_, mark_folder(as)), all);
    if (whole != nullptr) *whole = read;
    for (const platform::FileInfo& f : all) if (!f.directory) out.push_back(f.name);
    return out;
}
bool KeptStore::left_open() const {
    bool whole = true;
    return !marked(Mark::Open, &whole).empty() || !whole;
}

void KeptStore::describe(std::string_view id, std::string_view what, std::uint64_t bytes) const {
    const std::string file = platform::join(path(id), "state.json");
    Value state;
    if (!read_object(file, state)) return;
    state.set("what", Value(std::string(what)));
    state.set("bytes", Value(static_cast<std::int64_t>(bytes)));
    (void)platform::write_text(file, core::json::write(state));
}

bool KeptStore::make(std::string_view document, std::string_view what, std::string& id, std::string& error) const {
    static std::atomic<std::uint32_t> count{0};
    char number[32];
    std::snprintf(number, sizeof number, "-%04u", static_cast<unsigned>(count.fetch_add(1)));
    id = std::to_string(platform::wall_ns() / 1000000) + "-" + std::to_string(platform::current_process_id()) + number;
    const std::string at = path(id), file = platform::join(at, "state.json");
    const Value state(Object{{"document", Value(std::string(document))}, {"what", Value(std::string(what))}, {"kept_wall_ns", Value(platform::wall_ns())}});
    if (!platform::create_directories(at) || !platform::write_text(file, core::json::write(state))) { error = "cannot write " + file; return false; }
    hold(id);
    clean_store(id);
    release(id);
    return true;
}

std::vector<KeptEntry> KeptStore::list(bool* whole) const {
    std::vector<KeptEntry> out;
    std::vector<platform::FileInfo> entries;
    const bool read = platform::list_if_there(folder_, entries);
    if (whole != nullptr) *whole = read;
    for (const platform::FileInfo& e : entries) {
        Value state;
        if (!e.directory || e.link || !read_object(platform::join(path(e.name), "state.json"), state)) continue;
        const Value *at = state.find("kept_wall_ns"), *bytes = state.find("bytes");
        out.push_back({e.name, text_of(state, "document"), text_of(state, "what"), at != nullptr && at->is_number() ? at->as_int() : 0, bytes != nullptr && bytes->is_number() ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, bytes->as_int())) : folder_bytes(path(e.name))});
    }
    std::sort(out.begin(), out.end(), [](const KeptEntry& a, const KeptEntry& b) { return a.kept_wall_ns != b.kept_wall_ns ? a.kept_wall_ns > b.kept_wall_ns : a.id > b.id; });
    return out;
}

void KeptStore::clean_store(std::string_view creating) const {
    bool whole = true, marks = true;
    const std::vector<KeptEntry> all = list(&whole);
    std::set<std::string, std::less<>> stay;
    for (const KeptStore::Mark m : {KeptStore::Mark::Open, KeptStore::Mark::Stuck}) {
        for (std::string& id : marked(m, &marks)) stay.insert(std::move(id));
        whole = whole && marks;
    }
    if (!whole) return;  // an entry or a mark nobody saw is no reason to remove anything
    const auto held = [&](const std::string& id) {
        { const std::lock_guard lock(owner_->mutex); if (owner_->holds.contains(id)) return true; }
        std::vector<platform::FileInfo> files;
        return stay.contains(id) || !platform::list_directory(path(id), files) || std::any_of(files.begin(), files.end(), [&](const platform::FileInfo& f) { return f.name.starts_with(kHold) && alive(std::string_view(f.name).substr(kHold.size())); });
    };
    std::uint64_t sum = 0, free = 0;
    const std::uint64_t most = platform::free_disk_bytes(folder(), free) ? std::min(KeptStore::kNewestBytes, free / 10) : KeptStore::kNewestBytes;
    std::set<std::string, std::less<>> known;
    std::size_t unheld = 0;
    for (std::size_t i = 0; i < all.size(); ++i) {
        known.insert(all[i].id);
        const bool is_creating = !creating.empty() && all[i].id == creating;
        if (!is_creating && held(all[i].id)) continue;
        sum += all[i].bytes;
        ++unheld;
        if (is_creating || unheld == 1 || (unheld <= KeptStore::kNewest && sum <= most)) continue;
        (void)platform::remove_directory(path(all[i].id));
    }
    // what a crash left of an entry that was being made or removed: a folder that is sure to have no state.json
    std::vector<platform::FileInfo> folders;
    if (!platform::list_directory(folder(), folders)) return;
    const auto leftover = [&](const std::string& id) {
        std::vector<platform::FileInfo> files;
        return platform::list_directory_all(path(id), files) && std::ranges::none_of(files, [](const platform::FileInfo& f) { return f.name == "state.json"; });
    };
    constexpr std::int64_t kHour = std::int64_t{3'600'000'000'000};
    for (const platform::FileInfo& f : folders)
        if (f.directory && !f.link && !f.name.empty() && f.name.front() >= '0' && f.name.front() <= '9' && !known.contains(f.name) && f.modified_ns + kHour < platform::wall_ns() && leftover(f.name) && !held(f.name)) (void)platform::remove_directory(path(f.name));
}

void KeptStore::clean() const { clean_store({}); }

}  // namespace jage::editor
