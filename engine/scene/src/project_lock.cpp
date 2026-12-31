#include "jage/scene/project_lock.hpp"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "jage/platform/process.hpp"

namespace jage::scene {
namespace {
// the locks this thread holds, by the project's resolved folder: a second ProjectLock of the thread shares the first's file lock
struct Held {
    std::string project;
    std::weak_ptr<platform::FileLock> lock;
};
constinit thread_local std::vector<Held> t_held;

std::string key_of(const std::string& project) {
    const std::string resolved = platform::resolved_path(project);
    return resolved.empty() ? platform::normalize(project) : resolved;
}
}  // namespace

ProjectLock::~ProjectLock() { release(); }

bool ProjectLock::acquire(std::string_view project_view, std::string_view what, std::string& refusal) {
    release();
    busy_ = false;
    holder_.clear();
    const std::string project = platform::normalize(project_view), key = key_of(project);
    std::erase_if(t_held, [](const Held& h) { return h.lock.expired(); });
    for (const Held& h : t_held)
        if (h.project == key) {
            lock_ = h.lock.lock();
            return lock_ != nullptr;
        }
    const std::string file = platform::join(project, std::string(kProjectLockFile)), folder(platform::parent_path(file)), root = platform::resolved_path(project);
    // cache/ may lie outside the project (manual 11); the lock's own folder and file are no link: the note is written into the file
    if (platform::is_link(folder)) {
        const std::string target = platform::resolved_path(folder);
        if (target.empty() || root.empty() || !(target + "/").starts_with(root + "/")) { refusal = folder + " is a link that leaves the project: no writer locks a file outside it"; return false; }
    }
    if (platform::is_link(file)) { refusal = file + " is a link: no writer of the project writes its lock note into a file a link names; remove the link"; return false; }
    auto lock = std::make_shared<platform::FileLock>();
    bool busy = false;
    if (!platform::create_directories(folder) || !lock->acquire(file, &busy)) {
        busy_ = busy;
        if (busy) {
            (void)platform::FileLock::read_note(file, holder_);
            if (holder_.empty()) holder_ = "a process that has not named itself yet";
            refusal = holder_;
        } else {
            refusal = "cannot lock " + file + ": the folder is not writable or its file system takes no lock (a network mount without lock support), and the project is written only under its lock";
        }
        return false;
    }
    (void)lock->write_note(std::string(what) + ", process " + std::to_string(platform::current_process_id()));
    t_held.push_back(Held{key, lock});
    lock_ = std::move(lock);
    return true;
}

void ProjectLock::release() noexcept { lock_.reset(); }

}  // namespace jage::scene
