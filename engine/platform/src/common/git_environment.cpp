// The environment of every git child the engine starts: none of the caller's repository (manual 04, "Git children").
#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/confine.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"

namespace jage::platform {
namespace {

constexpr std::string_view kRepositoryVariables[] = {
    "GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_INDEX_VERSION", "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR",
    "GIT_NAMESPACE", "GIT_PREFIX", "GIT_CEILING_DIRECTORIES", "GIT_DISCOVERY_ACROSS_FILESYSTEM", "GIT_IMPLICIT_WORK_TREE", "GIT_GRAFT_FILE",
    "GIT_SHALLOW_FILE", "GIT_REPLACE_REF_BASE", "GIT_NO_REPLACE_OBJECTS", "GIT_QUARANTINE_PATH", "GIT_REFERENCE_BACKEND", "GIT_CONFIG", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT"};
constexpr std::string_view kNumberedConfig[] = {"GIT_CONFIG_KEY_", "GIT_CONFIG_VALUE_"};

char folded(char c) noexcept {
#if defined(_WIN32)
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
#else
    return c;
#endif
}
// Names as the system compares them: ASCII case folded on Windows, byte for byte elsewhere.
bool same_name(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return folded(x) == folded(y); });
}
bool starts_with_name(std::string_view name, std::string_view prefix) noexcept { return name.size() > prefix.size() && same_name(name.substr(0, prefix.size()), prefix); }

}  // namespace

bool is_git_repository_variable(std::string_view name) noexcept {
    for (const std::string_view v : kRepositoryVariables)
        if (same_name(name, v)) return true;
    for (const std::string_view prefix : kNumberedConfig)
        if (starts_with_name(name, prefix)) return true;
    return false;
}

std::vector<std::pair<std::string, std::string>> git_environment(std::span<const std::pair<std::string, std::string>> own) {
    std::vector<std::pair<std::string, std::string>> env;
    for (std::string& name : environment_names()) {
        if (is_git_repository_variable(name) || is_secret_variable(name)) continue;
        if (std::any_of(own.begin(), own.end(), [&](const auto& v) { return same_name(v.first, name); })) continue;
        std::string value;
        if (get_env(name, value)) env.emplace_back(std::move(name), std::move(value));
    }
    env.insert(env.end(), own.begin(), own.end());
    return env;
}

std::vector<std::pair<std::string, std::string>> git_reading_environment() {
    if (!confined()) return git_environment();
    static constexpr std::pair<std::string_view, std::string_view> kQuiet[] = {{"core.fsmonitor", "false"}, {"core.hooksPath", "/dev/null"}, {"core.sshCommand", ""}, {"core.pager", "cat"},
                                                                             {"protocol.allow", "never"}, {"fetch.negotiationAlgorithm", "noop"}, {"extensions.partialClone", ""}, {"log.showSignature", "false"}};
    std::vector<std::pair<std::string, std::string>> own{{"GIT_CONFIG_COUNT", std::to_string(std::size(kQuiet))}, {"GIT_NO_LAZY_FETCH", "1"}, {"GIT_OPTIONAL_LOCKS", "0"}, {"GIT_EXTERNAL_DIFF", ""}};
    for (std::size_t i = 0; i < std::size(kQuiet); ++i) {
        own.emplace_back("GIT_CONFIG_KEY_" + std::to_string(i), kQuiet[i].first);
        own.emplace_back("GIT_CONFIG_VALUE_" + std::to_string(i), kQuiet[i].second);
    }
    return git_environment(own);
}

}  // namespace jage::platform
