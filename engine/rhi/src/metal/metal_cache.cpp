// Metal's archiver folders in a JAGE-owned bundle cache on macOS and Mac Catalyst (manual 08, "Metal's archiver folders").
#include "metal_cache.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/file.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::rhi::metal_cache {

namespace {
// By archiver folder; never destroyed, so exit_now finds it after any static destructor.
struct Made {
    std::mutex mutex;
    std::unordered_map<std::string, std::unordered_set<std::string>> names;
};
Made& made() {
    static auto* m = new Made();
    return *m;
}
std::atomic<bool> g_cleanup_added{false};

// Who made a folder: tools/ci/check_test_caches.py tells a CI job's leftover from another checkout's by these paths.
const std::string& owner_note() {
    static const auto* note = new std::string("pid=" + std::to_string(platform::current_process_id()) + "\nexe=" + platform::executable_path() + "\ntmp=" + platform::temp_directory() + "\n");
    return *note;
}

// Around this file's own calls on Metal's folder, which a confined call does not reach.
platform::EngineRootAccess metal_folder(const std::string& dir) { return platform::EngineRootAccess(platform::EngineRoot::MetalCache, dir); }
}  // namespace

bool make_bundle_cache(const std::string& bundle_cache_dir) {
    const platform::EngineRootAccess own_folder = metal_folder(bundle_cache_dir);
    return platform::create_directories(bundle_cache_dir);
}

GpuArchiverWindow::GpuArchiverWindow(const std::string& bundle_cache_dir) {
    if (bundle_cache_dir.empty()) return;
    dir_ = platform::join(bundle_cache_dir, "com.apple.gpuarchiver");
    const platform::EngineRootAccess own_folder = metal_folder(dir_);
    (void)platform::create_directories(dir_);
    const std::string lock = platform::join(dir_, ".jage-gpuarchiver.lock");
    fd_ = ::open(lock.c_str(), O_CREAT | O_RDONLY | O_CLOEXEC, 0644);
    int rc = -1;
    if (fd_ >= 0) {
        while ((rc = ::flock(fd_, LOCK_EX)) != 0 && errno == EINTR) {}
    }
    if (rc != 0) {
        const int err = errno;
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true, std::memory_order_relaxed))
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: could not lock " + lock + " (" + std::strerror(err) + "); Metal's gpuarchiver folders of this process stay");
        return;
    }
    before_ = folders(&before_whole_);
}

GpuArchiverWindow::~GpuArchiverWindow() {
    if (fd_ >= 0) ::close(fd_);
}

void GpuArchiverWindow::take_made(std::unordered_set<std::string>& into) const {
    if (!locked() || !before_whole_) return;
    const platform::EngineRootAccess own_folder = metal_folder(dir_);
    std::vector<std::string> taken;
    for (const std::string& name : folders()) {
        if (!before_.contains(name)) {
            into.insert(name);
            taken.push_back(name);
        }
    }
    if (taken.empty()) return;
    for (const std::string& name : taken) (void)platform::write_text(platform::join(platform::join(dir_, name), kOwnerFile), owner_note());
    {
        Made& m = made();
        const std::lock_guard lock(m.mutex);
        m.names[dir_].insert(taken.begin(), taken.end());
    }
    if (!g_cleanup_added.exchange(true, std::memory_order_acq_rel)) platform::add_exit_cleanup(&remove_made_folders_now);
}

std::unordered_set<std::string> GpuArchiverWindow::folders(bool* whole) const {
    std::unordered_set<std::string> names;
    std::vector<platform::FileInfo> entries;
    const bool read = platform::list_directory(dir_, entries);
    if (whole != nullptr) *whole = read;
    for (const platform::FileInfo& entry : entries)
        if (entry.directory && entry.name.starts_with("gpuarchiver-")) names.insert(entry.name);
    return names;
}

// Metal never removes them; the archive in memory keeps its pipelines and makes a new folder when it needs one.
void remove_gpuarchiver_folders(const std::string& dir, std::unordered_set<std::string>& folders) {
    const platform::EngineRootAccess own_folder = metal_folder(dir);
    bool warned = false;
    std::vector<std::string> gone;
    for (auto it = folders.begin(); it != folders.end();) {
        const std::string victim = platform::join(dir, *it);
        if (platform::remove_directory(victim) || !platform::exists(victim)) {
            gone.push_back(*it);
            it = folders.erase(it);
            continue;
        }
        if (!warned) {
            warned = true;
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: could not remove gpuarchiver folder " + victim);
        }
        ++it;
    }
    if (gone.empty()) return;
    Made& m = made();
    const std::lock_guard lock(m.mutex);
    const auto at = m.names.find(dir);
    if (at == m.names.end()) return;
    for (const std::string& name : gone) at->second.erase(name);
    if (at->second.empty()) m.names.erase(at);
}

std::unordered_set<std::string> made_folders(const std::string& dir) {
    Made& m = made();
    const std::lock_guard lock(m.mutex);
    const auto at = m.names.find(dir);
    return at != m.names.end() ? at->second : std::unordered_set<std::string>{};
}

// Bounded waits: a thread stuck inside an add holds the archiver lock, and the folders this process made go without it then.
void remove_made_folders_now() noexcept {
    Made& m = made();
    std::unique_lock lock(m.mutex, std::defer_lock);
    for (int i = 0; i < 200 && !lock.try_lock(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!lock.owns_lock()) return;
    for (const auto& [dir, names] : m.names) {
        const platform::EngineRootAccess own_folder = metal_folder(dir);
        const int fd = ::open(platform::join(dir, ".jage-gpuarchiver.lock").c_str(), O_RDONLY | O_CLOEXEC);
        bool held = false;
        for (int i = 0; fd >= 0 && i < 200; ++i) {
            if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                held = true;
                break;
            }
            if (errno != EWOULDBLOCK && errno != EINTR) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (const std::string& name : names) (void)platform::remove_directory(platform::join(dir, name));
        if (held) (void)::flock(fd, LOCK_UN);
        if (fd >= 0) ::close(fd);
    }
    m.names.clear();
}

}  // namespace jage::rhi::metal_cache
