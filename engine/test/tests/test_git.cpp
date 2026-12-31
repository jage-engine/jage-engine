#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/git.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace t = jage::test;

namespace {

bool git(const std::string& repo, std::initializer_list<std::string_view> args, std::string* out = nullptr) {
    std::vector<std::string_view> all{"-C", repo};
    all.insert(all.end(), args.begin(), args.end());
    p::ProcessResult r;
    const bool ok = p::run_process(p::ProgramClass::Toolchain, "git", all, r) && r.exit_code == 0;
    if (out != nullptr) *out = r.stdout_text;
    return ok;
}

// Every file below `dir` with the hash of its bytes, in name order: equal texts mean an untouched folder.
std::string snapshot(const std::string& dir) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(dir, entries)) return "unlisted " + dir;
    std::string text;
    for (const p::FileInfo& e : entries) {
        const std::string path = p::join(dir, e.name);
        if (e.directory) {
            text += snapshot(path);
            continue;
        }
        std::vector<std::uint8_t> bytes;
        text += path + ' ' + (p::read_file(path, bytes) ? jage::core::sha256(bytes).hex() : std::string("unreadable")) + '\n';
    }
    return text;
}

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { (void)(had_ ? p::set_env(name_, before_) : p::unset_env(name_)); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

}  // namespace

JAGE_TEST(git, only_names_that_start_with_git_are_git_variables) {
    JAGE_CHECK(t::is_git_variable("GIT_DIR") && t::is_git_variable("git_work_tree") && t::is_git_variable("GIT_"));
    JAGE_CHECK(!t::is_git_variable("GIT") && !t::is_git_variable("HOME") && !t::is_git_variable("MY_GIT_DIR"));
}

JAGE_TEST(git, a_test_repository_starts_no_background_maintenance) {
    const t::TempDir temp("git-maintenance");
    const std::string repo = temp.child("repo"), trace = temp.child("trace.json");
    const t::GitIsolation isolated;
    const EnvVar events("GIT_TRACE2_EVENT", trace);
    JAGE_CHECK(isolated.ok() && p::create_directories(repo) && git(repo, {"init", "-q"}) &&
               git(repo, {"-c", "user.name=t", "-c", "user.email=t@invalid", "-c", "commit.gpgsign=false", "commit", "-q", "--allow-empty", "-m", "one"}));
    std::string text;
    JAGE_CHECK(p::read_text(trace, text) && text.find("\"commit\"") != std::string::npos);
    if (text.find("\"maintenance\"") != std::string::npos) std::printf("    git started maintenance:\n%s\n", text.c_str());
    JAGE_CHECK(text.find("\"maintenance\"") == std::string::npos);
}

JAGE_TEST(git, a_test_repository_leaves_the_repository_of_the_callers_git_variables_untouched) {
    const t::TempDir temp("git-isolation");
    const std::string caller = temp.child("caller"), work = temp.child("work"), git_dir = p::join(caller, ".git");
    {
        const t::GitIsolation clean;
        JAGE_CHECK(p::create_directories(caller) && git(caller, {"init", "-q"}) &&
                   git(caller, {"-c", "user.name=caller", "-c", "user.email=caller@invalid", "-c", "commit.gpgsign=false", "commit", "-q", "--allow-empty", "-m", "caller"}));
    }
    const std::string before = snapshot(git_dir);
    JAGE_CHECK(before.find("HEAD ") != std::string::npos && before.find("config ") != std::string::npos);
    {
        const EnvVar dir("GIT_DIR", git_dir), tree("GIT_WORK_TREE", caller), index("GIT_INDEX_FILE", p::join(git_dir, "index"));
        {
            const t::GitIsolation isolated;
            std::string value, user;
            JAGE_CHECK(isolated.ok() && !p::get_env("GIT_DIR", value) && !p::get_env("GIT_WORK_TREE", value) && !p::get_env("GIT_INDEX_FILE", value));
            JAGE_CHECK(p::get_env("HOME", value) && value == isolated.home() && p::get_env("GIT_CONFIG_NOSYSTEM", value) && value == "1");
            JAGE_CHECK(p::create_directories(work) && git(work, {"init", "-q"}) && git(work, {"config", "user.name", "Test"}) && git(work, {"config", "user.email", "t@example.com"}));
            JAGE_CHECK(git(work, {"-c", "commit.gpgsign=false", "commit", "-q", "--allow-empty", "-m", "work"}) && git(work, {"tag", "v0.1.0"}) && git(work, {"branch", "behind"}));
            JAGE_CHECK(!git(work, {"config", "--global", "user.name"}, &user) && user.empty());
            JAGE_CHECK(p::exists(p::join(work, ".git/refs/tags/v0.1.0")));
        }
        std::string value;
        JAGE_CHECK(p::get_env("GIT_DIR", value) && value == git_dir);
    }
    const std::string after = snapshot(git_dir);
    if (after != before) std::printf("    the caller's repository changed:\n--- before\n%s\n--- after\n%s\n", before.c_str(), after.c_str());
    JAGE_CHECK(after == before);
}
