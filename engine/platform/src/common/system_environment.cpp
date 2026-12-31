// The variables of this machine a program needs to run, for a child that gets nothing else of this process's environment.
#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/process.hpp"

namespace jage::platform {
namespace {

constexpr std::string_view kSystemVariables[] = {
#if defined(_WIN32)
    "PATH", "PATHEXT", "SystemRoot", "SystemDrive", "windir", "ComSpec", "OS", "USERPROFILE", "HOMEDRIVE", "HOMEPATH", "USERNAME",
    "APPDATA", "LOCALAPPDATA", "ProgramData", "ProgramFiles", "ProgramFiles(x86)", "CommonProgramFiles", "NUMBER_OF_PROCESSORS", "PROCESSOR_ARCHITECTURE",
#else
    "PATH", "HOME", "USER", "LANG",
#endif
};
constexpr std::string_view kTemporaryVariables[] = {"TMPDIR", "TEMP", "TMP"};

bool same_name(std::string_view a, std::string_view b) noexcept {
#if defined(_WIN32)
    const auto folded = [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; };
    return std::ranges::equal(a, b, {}, folded, folded);
#else
    return a == b;
#endif
}

}  // namespace

std::vector<std::pair<std::string, std::string>> system_environment() {
    std::vector<std::pair<std::string, std::string>> environment;
    for (const std::string_view name : kSystemVariables)
        if (std::string value; get_env(name, value)) environment.emplace_back(name, std::move(value));
    return environment;
}

bool is_system_variable(std::string_view name) noexcept {
    const auto same = [&](std::string_view known) { return same_name(name, known); };
    return std::ranges::any_of(kSystemVariables, same) || std::ranges::any_of(kTemporaryVariables, same);
}

}  // namespace jage::platform
