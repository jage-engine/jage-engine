// The engine's own folders of the user.
#include <optional>
#include <string>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "role_folder_internal.hpp"

namespace jage::platform {

void make_user_folder(const std::string& folder, std::string_view app) {
    std::optional<EngineRootAccess> own;
    if (app == kEngineFolder) own.emplace(EngineRoot::Platform, folder);
    if (create_directories(folder) && reopen_own_folder(folder)) core::emit(core::Severity::Info, "platform", reopened_text(folder));
}

std::string engine_data_directory() { return user_data_directory(kEngineFolder); }
std::string engine_local_data_directory() { return user_local_data_directory(kEngineFolder); }
std::string engine_cache_directory() { return user_cache_directory(kEngineFolder); }

}  // namespace jage::platform
