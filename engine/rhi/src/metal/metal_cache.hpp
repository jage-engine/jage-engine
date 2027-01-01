#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/core/apple_system.hpp"

namespace jage::rhi::metal_cache {

// Whether this process owns its DARWIN_USER_CACHE_DIR/<bundle_id> folder (JAGE tool/test id or JageBuildId in Info.plist).
[[nodiscard]] inline bool is_jage_owned_bundle(std::string_view bundle_id, bool has_jage_build_id) noexcept {
    if (bundle_id.empty()) return false;
    return has_jage_build_id || bundle_id == "io.jage.engine" || bundle_id.starts_with("de.silentfuture.jage-test.");
}

enum class AppleSystem : std::uint8_t { MacOS, Catalyst, Ios, IosSimulator };

[[nodiscard]] constexpr bool on_a_mac(AppleSystem system) noexcept { return system == AppleSystem::MacOS || system == AppleSystem::Catalyst; }

// On a Mac Metal's own cache serves a second start and an archive of the engine's costs more than it returns (manual 08, "A Mac keeps no binary archive").
[[nodiscard]] constexpr bool uses_binary_archives(AppleSystem system) noexcept { return !on_a_mac(system); }

#if defined(__APPLE__)
[[nodiscard]] constexpr AppleSystem this_system() noexcept {
#if JAGE_OS_MACOS
    return AppleSystem::MacOS;
#elif JAGE_OS_CATALYST
    return AppleSystem::Catalyst;
#elif TARGET_OS_SIMULATOR
    return AppleSystem::IosSimulator;
#else
    return AppleSystem::Ios;
#endif
}
#endif

// Makes the bundle's folder in Metal's cache, for a confined call too.
bool make_bundle_cache(const std::string& bundle_cache_dir);

// The two folders below the engine's Metal cache folder in which older engines kept archives on a Mac.
inline constexpr std::string_view kArchiveFolders[] = {"no-shader-validation", "shader-validation"};
// Whether `name` is a file such an engine wrote there: an archive, its key list, or the copy a store or a load makes (`temporary`).
[[nodiscard]] bool is_left_archive_file(std::string_view name, bool& temporary) noexcept;
// Removes those files from the two folders of `base`, a copy once it is stale, and a folder that is empty then. Returns the files removed.
std::uint32_t remove_left_archives(const std::string& base);

}  // namespace jage::rhi::metal_cache
