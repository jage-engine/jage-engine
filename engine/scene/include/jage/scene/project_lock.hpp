#pragma once
#include <memory>
#include <string>
#include <string_view>

#include "jage/platform/file.hpp"

namespace jage::scene {

// The lock every writer of a project's own files holds (manual 11, "One writer"): jage package, Project::save and the editor's saves.
inline constexpr std::string_view kProjectLockFile = "cache/packages/write.lock";

// One writer per project across processes and threads; the same thread may take it again for the project it holds, released in any order.
class ProjectLock {
public:
    ProjectLock() = default;
    ~ProjectLock();
    ProjectLock(const ProjectLock&) = delete;
    ProjectLock& operator=(const ProjectLock&) = delete;
    // `what` names the writer in the lock's note ("jage package add"); false with the reason, busy() when another writer holds it.
    [[nodiscard]] bool acquire(std::string_view project, std::string_view what, std::string& refusal);
    [[nodiscard]] bool busy() const noexcept { return busy_; }
    [[nodiscard]] const std::string& holder() const noexcept { return holder_; }  // the other writer's note while busy()
    void release() noexcept;

private:
    std::shared_ptr<platform::FileLock> lock_;  // shared by the thread's locks of one project; the file lock ends with the last
    std::string holder_;
    bool busy_ = false;
};

}  // namespace jage::scene
