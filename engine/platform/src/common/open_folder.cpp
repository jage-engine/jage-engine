#include "jage/platform/open_folder.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <utility>

#include "jage/core/frame_thread.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform {

struct detail::KnownFolder {
    std::uint32_t open = 0;       // the OpenFolders of it
    std::uint32_t writers = 0;    // running jobs that wrote below it
    std::uint64_t closed_at = 0;  // the folder_time() of its last closing
    std::vector<std::weak_ptr<std::function<void()>>> on_close;
    static FolderTimeScope* outer(const FolderTimeScope& s) noexcept { return s.outer_; }
    static std::uint64_t submitted(const FolderTimeScope& s) noexcept { return s.submitted_; }
    static std::vector<std::shared_ptr<KnownFolder>>& wrote(FolderTimeScope& s) noexcept { return s.wrote_; }
};

namespace {
using Known = std::shared_ptr<detail::KnownFolder>;
struct Folders {
    std::mutex mutex;
    std::condition_variable ended;
    std::map<std::string, Known, std::less<>> by_path;  // as given and resolved
};
Folders& folders() {
    static auto* const f = new Folders;  // jobs end after the statics
    return *f;
}
std::atomic<std::uint64_t> g_time{1};
std::atomic<bool> g_any{false};  // a folder was opened in this process
constinit thread_local FolderTimeScope* t_job = nullptr;

std::string key_of(std::string_view path) {
    std::string key = normalize(is_absolute(path) ? std::string(path) : join(current_directory(), path));
    while (key.size() > 1 && key.back() == '/') key.pop_back();
#if defined(_WIN32)
    for (char& c : key) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
    return key;
}

// `see` is asked for each known folder that holds `path`, itself among them, until it answers true.
template <typename See>
bool holds(const Folders& f, std::string_view path, const See& see) {
    const std::string key = key_of(path);
    for (std::string_view at = key; !at.empty();) {
        if (const auto it = f.by_path.find(at); it != f.by_path.end() && see(it->second)) return true;
        const std::size_t cut = at.rfind('/');
        if (cut == std::string_view::npos) break;
        at = at.substr(0, cut);
    }
    return false;
}

bool shut_since(const detail::KnownFolder& f, std::uint64_t time) noexcept { return f.open == 0 && f.closed_at > time; }
}  // namespace

OpenFolder::OpenFolder(std::string_view folder) {
    const std::string given = key_of(folder), resolved = resolved_path(folder);
    const std::string real = resolved.empty() ? given : key_of(resolved);
    Folders& f = folders();
    const std::lock_guard lock(f.mutex);
    for (const std::string& at : {real, given})
        if (const auto it = f.by_path.find(at); folder_ == nullptr && it != f.by_path.end()) folder_ = it->second;
    if (folder_ == nullptr) folder_ = std::make_shared<detail::KnownFolder>();
    f.by_path.insert_or_assign(real, folder_);
    f.by_path.insert_or_assign(given, folder_);
    ++folder_->open;
    g_any.store(true, std::memory_order_release);
}

void OpenFolder::close() noexcept {
    if (!std::exchange(open_, false)) return;
    decltype(folder_->on_close) pending;
    {
        const std::lock_guard lock(folders().mutex);
        if (--folder_->open != 0) return;
        folder_->closed_at = g_time.fetch_add(1, std::memory_order_acq_rel) + 1;
        pending.swap(folder_->on_close);
    }
    for (const auto& entry : pending) if (const auto stop = entry.lock()) (*stop)();
}

detail::FolderClose detail::on_folder_close(std::string_view folder, std::uint64_t submitted, std::function<void()> stop) {
    const std::string key = key_of(folder);
    Folders& f = folders();
    {
        const std::lock_guard lock(f.mutex);
        const auto it = f.by_path.find(key);
        if (it == f.by_path.end()) return {};
        KnownFolder& k = *it->second;
        if (k.closed_at <= submitted) {
            if (k.open == 0) return {};
            std::erase_if(k.on_close, [](const auto& entry) { return entry.expired(); });
            auto call = std::make_shared<std::function<void()>>(std::move(stop));
            k.on_close.push_back(call);
            return call;
        }
    }
    stop();  // the folder closed while the job was getting ready
    return {};
}

void OpenFolder::finish() {
    close();
    std::uint32_t own = 0;  // jobs this thread is inside of
    for (FolderTimeScope* job = t_job; job != nullptr; job = detail::KnownFolder::outer(*job))
        if (std::ranges::count(detail::KnownFolder::wrote(*job), folder_) != 0) ++own;
    Folders& f = folders();
    std::unique_lock lock(f.mutex);
    const auto quiet = [&] { return folder_->open != 0 || folder_->writers <= own; };
    if (quiet()) return;
    const core::LoadWait held("the last jobs of a closed project");
    f.ended.wait(lock, quiet);
}

std::uint64_t folder_time() noexcept { return t_job != nullptr ? detail::KnownFolder::submitted(*t_job) : g_time.load(std::memory_order_acquire); }

FolderTimeScope::FolderTimeScope(std::uint64_t submitted) noexcept : submitted_(submitted), outer_(std::exchange(t_job, this)) {}

FolderTimeScope::~FolderTimeScope() {
    t_job = outer_;
    if (wrote_.empty()) return;
    Folders& f = folders();
    {
        const std::lock_guard lock(f.mutex);
        for (const Known& k : wrote_) --k->writers;
    }
    f.ended.notify_all();
}

bool closed_since(std::string_view path, std::uint64_t time) {
    if (!g_any.load(std::memory_order_acquire)) return false;
    Folders& f = folders();
    const std::lock_guard lock(f.mutex);
    return holds(f, path, [time](const Known& k) { return shut_since(*k, time); });
}

bool closed_to_this_job(std::string_view path) { return t_job != nullptr && closed_since(path, detail::KnownFolder::submitted(*t_job)); }

bool detail::refused_by_closing(std::string_view path) {
    if (t_job == nullptr || !g_any.load(std::memory_order_acquire)) return false;
    const std::uint64_t submitted = KnownFolder::submitted(*t_job);
    std::vector<Known>& wrote = KnownFolder::wrote(*t_job);
    Folders& f = folders();
    const std::lock_guard lock(f.mutex);
    return holds(f, path, [&](const Known& k) {
        if (shut_since(*k, submitted)) return true;
        if (k->open != 0 && std::ranges::find(wrote, k) == wrote.end()) {
            wrote.push_back(k);
            ++k->writers;
        }
        return false;
    });
}

}  // namespace jage::platform
