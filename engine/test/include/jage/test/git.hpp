#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/test/test.hpp"

namespace jage::test {

// True for a variable of git's that a test's own repository never inherits: every GIT_ name (manual 01, "Git in tests").
[[nodiscard]] bool is_git_variable(std::string_view name) noexcept;

// While it lives, git this process starts sees no GIT_ variable of the caller, HOME and a global configuration of its own that only
// turns off automatic maintenance and gc, and no system configuration (manual 01, "Git in tests"); the caller's variables come back when it ends.
class GitIsolation {
public:
    GitIsolation();
    ~GitIsolation();
    GitIsolation(const GitIsolation&) = delete;
    GitIsolation& operator=(const GitIsolation&) = delete;
    GitIsolation(GitIsolation&&) = delete;
    GitIsolation& operator=(GitIsolation&&) = delete;

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const std::string& home() const noexcept JAGE_LIFETIMEBOUND { return home_.path(); }
private:
    TempDir home_;
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
    bool ok_ = false;
};

}  // namespace jage::test
