#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "jage/platform/file.hpp"

namespace jage::platform {

// A root the program chose, not rule-checked itself, and its resolved spelling (manual 04, "Resolved roots").
enum class RootState : std::uint8_t { Unresolved, Resolved, Missing, Unresolvable };

class ResolvedRoot {
public:
    // Resolves on first use, never at construction; an empty folder is Missing for good.
    explicit ResolvedRoot(std::string folder_as_given);
    // A child root whose spelling is the parent's resolved spelling plus `part`, taken at each resolve.
    ResolvedRoot(std::shared_ptr<const ResolvedRoot> parent, std::string part);
    ResolvedRoot(const ResolvedRoot&) = delete;
    ResolvedRoot& operator=(const ResolvedRoot&) = delete;

    // path_inside against the resolved spelling; a refusal of class RootUnresolved or RootMissing resolves again once and retries once.
    [[nodiscard]] bool inside(std::string_view relative, std::string& full, std::string& error, FolderItself itself = FolderItself::Refused, PathRefusal* why = nullptr) const;
    // The part of `folder`, a full path this root gave out earlier, below the spelling it was given out under; nothing on disk.
    [[nodiscard]] bool relative_of(std::string_view folder, std::string& relative, std::string& error) const;
    // inside() for `child` of such a folder; a folder that is not below this root is refused.
    [[nodiscard]] bool below(std::string_view folder, std::string_view child, std::string& full, std::string& error, PathRefusal* why = nullptr) const;
    // inside(), then write_file_below from the resolved spelling (write_file on a mount, which refuses); `full` names the file.
    [[nodiscard]] bool write_file(std::string_view relative, std::span<const std::uint8_t> data, std::string& full, std::string& error, bool make_folders = false, PathRefusal* why = nullptr) const;
    [[nodiscard]] RootState state() const;
    // The resolved spelling by value, resolving again while it is not Resolved; empty unless Resolved.
    [[nodiscard]] std::string resolved() const;
    // Display and messages only.
    [[nodiscard]] const std::string& as_given() const noexcept { return given_; }
    // Both Resolved, and this spelling equal to or below the other's.
    [[nodiscard]] bool within(const ResolvedRoot& other) const;
    // Resolves done so far (tests count the retry with it).
    [[nodiscard]] std::uint64_t resolves() const noexcept { return resolves_.load(std::memory_order_relaxed); }

private:
    struct Snapshot { RootState state; std::string spelling; };
    [[nodiscard]] Snapshot snapshot() const;
    Snapshot resolve() const;

    std::string given_;
    std::shared_ptr<const ResolvedRoot> parent_;
    std::string part_;
    mutable std::mutex mutex_;
    mutable std::string resolved_;
    mutable RootState state_ = RootState::Unresolved;
    mutable std::atomic<std::uint64_t> resolves_{0};
};

// `child` of `folder`: checked by `root` when one is given (a folder of a project), joined when none is (a folder outside any project).
[[nodiscard]] bool checked_child(const ResolvedRoot* root, std::string_view folder, std::string_view child, std::string& full, std::string& error);

}  // namespace jage::platform
