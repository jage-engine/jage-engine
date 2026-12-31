#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>

#include "jage/core/apple_system.hpp"

namespace jage::rhi::metal_cache {

// Whether this process owns its DARWIN_USER_CACHE_DIR/<bundle_id> folder (JAGE tool/test id or JageBuildId in Info.plist).
[[nodiscard]] inline bool is_jage_owned_bundle(std::string_view bundle_id, bool has_jage_build_id) noexcept {
    if (bundle_id.empty()) return false;
    return has_jage_build_id || bundle_id == "io.jage.engine" || bundle_id.starts_with("de.silentfuture.jage-test.");
}

// The file take_made leaves in each folder it takes: the process, its executable and its temp folder (manual 08, "Metal's archiver folders").
inline constexpr std::string_view kOwnerFile = ".jage-owner";

enum class AppleSystem : std::uint8_t { MacOS, Catalyst, Ios, IosSimulator };

// The two systems on a Mac share Metal's bundle cache, com.apple.gpuarchiver among it (manual 08, "Metal's archiver folders").
[[nodiscard]] constexpr bool keeps_gpuarchiver(AppleSystem system) noexcept {
    return system == AppleSystem::MacOS || system == AppleSystem::Catalyst;
}

// Mac Catalyst's Metal makes no pipeline from an archive it stored: there the device keeps none (manual 08, "Mac Catalyst keeps no binary archive").
[[nodiscard]] constexpr bool uses_binary_archives(AppleSystem system) noexcept { return system != AppleSystem::Catalyst; }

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

// The bundle's exclusive archiver lock and the gpuarchiver-* folders there when it was taken; it makes com.apple.gpuarchiver.
class GpuArchiverWindow {
public:
    explicit GpuArchiverWindow(const std::string& bundle_cache_dir);
    ~GpuArchiverWindow();
    GpuArchiverWindow(const GpuArchiverWindow&) = delete;
    GpuArchiverWindow& operator=(const GpuArchiverWindow&) = delete;
    [[nodiscard]] bool locked() const noexcept { return fd_ >= 0; }
    [[nodiscard]] const std::string& dir() const noexcept { return dir_; }
    // the folders Metal made while the lock was held
    void take_made(std::unordered_set<std::string>& into) const;

private:
    [[nodiscard]] std::unordered_set<std::string> folders(bool* whole = nullptr) const;
    std::string dir_;
    int fd_ = -1;
    bool before_whole_ = false;  // else a folder another process made would pass for one of this window
    std::unordered_set<std::string> before_;
};

// Removes the named folders of dir and forgets each one that is gone; the first that stays emits one warning.
void remove_gpuarchiver_folders(const std::string& dir, std::unordered_set<std::string>& folders);

// The folders a window took that no remove reached yet; platform::exit_now removes them (manual 08, "Metal's archiver folders").
[[nodiscard]] std::unordered_set<std::string> made_folders(const std::string& dir);
void remove_made_folders_now() noexcept;

}  // namespace jage::rhi::metal_cache
