#include "jage/test/git.hpp"

#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::test {

namespace p = jage::platform;

namespace {

constexpr const char* kGlobalConfig = "[maintenance]\n\tauto = false\n[gc]\n\tauto = 0\n";

}  // namespace

bool is_git_variable(std::string_view name) noexcept {
    constexpr std::string_view kPrefix = "GIT_";
    if (name.size() < kPrefix.size()) return false;
    for (std::size_t i = 0; i < kPrefix.size(); ++i) {
        const char c = name[i] >= 'a' && name[i] <= 'z' ? static_cast<char>(name[i] - 'a' + 'A') : name[i];
        if (c != kPrefix[i]) return false;
    }
    return true;
}

GitIsolation::GitIsolation() : home_("git-home") {
    bool ok = true;
    const auto save = [&](const std::string& name) {
        for (const auto& [saved, value] : saved_)
            if (saved == name) return;
        std::string value;
        saved_.emplace_back(name, p::get_env(name, value) ? std::optional<std::string>(value) : std::nullopt);
    };
    for (const std::string& name : p::environment_names()) {
        if (!is_git_variable(name)) continue;
        save(name);
        ok = p::unset_env(name) && ok;
    }
    const std::string config = p::join(home_.path(), ".gitconfig");
    ok = p::write_text(config, kGlobalConfig) && ok;
    // JAGE_USER_CACHE_DIR and JAGE_USER_DATA_DIR stay as the caller set them
    for (const auto& [name, value] : {std::pair<std::string, std::string>{"HOME", home_.path()}, {"GIT_CONFIG_GLOBAL", config}, {"GIT_CONFIG_NOSYSTEM", "1"}}) {
        save(name);
        ok = p::set_env(name, value) && ok;
    }
    ok_ = ok;
    JAGE_CHECK(ok_);
}

GitIsolation::~GitIsolation() {
    for (auto it = saved_.rbegin(); it != saved_.rend(); ++it)
        (void)(it->second ? p::set_env(it->first, *it->second) : p::unset_env(it->first));
}

}  // namespace jage::test
