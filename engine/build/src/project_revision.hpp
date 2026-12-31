#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "jage/build/build.hpp"
#include "jage/build/metal_library.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::detail {

struct ProjectRevision {
    std::string commit = "unknown";
    std::optional<bool> dirty;
};

// Whether the PATH's git is Apple's own without the developer tools behind it: it opens a window that offers them.
inline bool git_offers_developer_tools() {
    if (host_platform() != "macos") return false;
    std::string path;
    if (!platform::get_env("PATH", path)) path = "/usr/bin:/bin";
    for (std::size_t at = 0; at <= path.size();) {
        const std::size_t end = std::min(path.find(':', at), path.size());
        const std::string git = platform::join(path.substr(at, end - at), "git");
        if (platform::is_executable(git)) return git == "/usr/bin/git" && !has_developer_tool("git");
        at = end + 1;
    }
    return false;
}

inline ProjectRevision project_revision(std::string_view root, bool check_changes = true) {
    ProjectRevision revision;
    if (root.empty() || git_offers_developer_tools()) return revision;
    const auto env = platform::git_reading_environment();
    const auto run = [&](std::span<const std::string_view> args, std::string* output) {
        platform::Process git;
        if (!git.start(platform::ProgramClass::Toolchain, "git", args, {}, true, env, platform::ProcessTree::Whole, true)) return -1;
        git.close_stdin();
        const int code = git.wait(2000);
        if (code < 0) git.kill();
        else if (output) (void)git.read(*output, 0);
        return code;
    };
    const std::string_view tracked[] = {"-C", root, "--no-optional-locks", "ls-files", "--error-unmatch", "--", "project.json"};
    if (run(tracked, nullptr) != 0) return revision;
    const std::string_view head[] = {"-C", root, "rev-parse", "--verify", "HEAD"};
    std::string commit;
    if (run(head, &commit) != 0) return revision;
    while (!commit.empty() && (commit.back() == '\n' || commit.back() == '\r')) commit.pop_back();
    if ((commit.size() != 40 && commit.size() != 64) || commit.find_first_not_of("0123456789abcdef") != commit.npos) return revision;
    revision.commit = commit;
    if (!check_changes) return revision;
    const std::string_view changes[] = {"-C", root, "--no-optional-locks", "diff", "--quiet", "--no-ext-diff", "--no-textconv",
                                        "--ignore-submodules=untracked", commit, "--", "."};
    const int changed = run(changes, nullptr);
    if (changed == 0 || changed == 1) revision.dirty = changed == 1;
    return revision;
}

}  // namespace jage::build::detail
