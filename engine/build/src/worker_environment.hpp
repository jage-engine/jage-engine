#pragma once
#include <algorithm>
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"

namespace jage::build::detail {
using WorkerVariable = std::pair<std::string, std::string>;

inline std::vector<WorkerVariable> worker_environment(std::span<const WorkerVariable> settings) {
    std::vector<WorkerVariable> env(settings.begin(), settings.end());
    const auto add = [&](WorkerVariable variable) {
        if (!platform::is_secret_variable(variable.first) && std::ranges::find(env, variable.first, &WorkerVariable::first) == env.end())
            env.push_back(std::move(variable));
    };
    for (auto& pair : platform::system_environment()) add(std::move(pair));
    for (const char* name : {"TMPDIR", "TMP", "TEMP", "JAGE_DOTNET_ROOT", "DOTNET_ROOT", "JAGE_BUILD_TEST_CHILD", "JAGE_SHADER_LIBRARY",
                             "JAGE_USER_CACHE_DIR", "JAGE_USER_DATA_DIR", "JAGE_PIPELINE_CACHE", "VK_ICD_FILENAMES", "VK_DRIVER_FILES"}) {
        std::string value;
        if (platform::get_env(name, value)) add({name, std::move(value)});
    }
    return env;
}
}  // namespace jage::build::detail
