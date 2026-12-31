#pragma once
// A project's folder while this process has it open, and the pool jobs that outlive it (manual 04, "Closed folders").
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace jage::platform {

namespace detail { struct KnownFolder; }

// While one lives, `folder` is open. Once the last of a folder has closed, a pool job submitted before that makes, writes and removes nothing
// below it, until the folder is open again. Jobs submitted later, threads and the calling code are not held.
class OpenFolder {
public:
    explicit OpenFolder(std::string_view folder);
    ~OpenFolder() { if (open_) finish(); }
    OpenFolder(const OpenFolder&) = delete;
    OpenFolder& operator=(const OpenFolder&) = delete;
    void close() noexcept;  // for a thread that runs frames: waits for nothing, a file whose write has begun is still finished
    void finish();          // closes and waits for the jobs that wrote below the folder: afterwards it can go

private:
    std::shared_ptr<detail::KnownFolder> folder_;
    bool open_ = true;
};

// The point in time of a job's submission, or now, among the closings of folders; a job's own jobs take its point along.
[[nodiscard]] std::uint64_t folder_time() noexcept;
// True when the folder that holds `path` has closed after `time` and is not open again: what is still made for it is for nobody.
[[nodiscard]] bool closed_since(std::string_view path, std::uint64_t time);
[[nodiscard]] bool closed_to_this_job(std::string_view path);  // since the running job was submitted; false outside a pool job
// Around a pool job's run and its end, with the folder_time() of its submission.
class FolderTimeScope {
public:
    explicit FolderTimeScope(std::uint64_t submitted) noexcept;
    ~FolderTimeScope();
    FolderTimeScope(const FolderTimeScope&) = delete;
    FolderTimeScope& operator=(const FolderTimeScope&) = delete;

private:
    friend struct detail::KnownFolder;
    std::uint64_t submitted_;
    FolderTimeScope* outer_;
    std::vector<std::shared_ptr<detail::KnownFolder>> wrote_;  // the open folders this job wrote below
};

namespace detail {
// A job with an open file can be queued when the last user closes the folder. Notify it even if no worker is free.
using FolderClose = std::shared_ptr<std::function<void()>>;
[[nodiscard]] FolderClose on_folder_close(std::string_view folder, std::uint64_t submitted, std::function<void()> stop);
// The file layer's question before it writes, makes or removes `path`; false notes the job as one that writes below an open folder.
[[nodiscard]] bool refused_by_closing(std::string_view path);
}

}  // namespace jage::platform
