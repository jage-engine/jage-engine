#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN

// The iOS exporter's parts: the bundle's Info.plist, its identifier and orientations, the provisioning profile, the signing identity and the run's exit line (manual 28, "iOS").
namespace jage::build::ios {

// The three bundles `jage build --platform ios` makes: a device's, the simulator's (--simulator) and a Mac Catalyst app (--catalyst).
enum class Variant : std::uint8_t { Device, Simulator, Catalyst };
// The runtime.json "variant" of an iOS runtime, the SDK its preset builds against: iphoneos, iphonesimulator, maccatalyst.
[[nodiscard]] std::string_view variant_sdk(Variant v) noexcept;
// The LC_BUILD_VERSION platform of the variant's Mach-O images: 2 (iOS), 7 (iOS simulator), 6 (Mac Catalyst).
[[nodiscard]] std::uint32_t variant_platform(Variant v) noexcept;
// The preset whose build tree holds the variant's runtime and modules.
[[nodiscard]] std::string_view variant_preset(Variant v) noexcept;
inline constexpr std::string_view kMinimumOs = "18.0";              // MinimumOSVersion
inline constexpr std::string_view kCatalystMinimumSystem = "15.0";  // the macOS that runs iOS 18's UIKit
inline constexpr std::string_view kMinXcode = "27.2";               // the oldest Xcode a build of this engine was proven with
inline constexpr std::string_view kLaunchColorName = "JageSplashBackground";  // UILaunchScreen UIColorName in Assets.car

// de.silentfuture.<the project's name lowercased, reduced to a-z, 0-9 and hyphens>
[[nodiscard]] std::string default_bundle_id(std::string_view project_name);
// Apple's rule: letters, digits, hyphens and periods, two parts or more.
[[nodiscard]] bool valid_bundle_id(std::string_view id) noexcept;
// --bundle-id, else player.ios.bundle_id, else the default; a bad --bundle-id is named.
[[nodiscard]] bool bundle_id(std::string_view option, const AppSettings& app, std::string_view project_name, std::string& out, std::string& error);

// The values of player.orientations, and the default (both landscapes).
[[nodiscard]] std::span<const std::string_view> orientation_names() noexcept;
[[nodiscard]] std::vector<std::string> default_orientations();
// A list of known names, each once and at least one; the error names the value.
[[nodiscard]] bool check_orientations(const std::vector<std::string>& names, std::string& error);

// Optional Apple storage and backup declarations written into Info.plist when configured.
struct StoragePlist {
    bool configured = false;
    bool exclude_cache_from_backup = true;
    bool backup_saves = true;
    std::vector<std::string> exclude_from_backup;
    std::string icloud_container;
    bool icloud_document_scope_public = false;
    std::string icloud_folder_levels = "Any";
};

// What Info.plist of an iOS bundle says.
struct Bundle {
    AppSettings app;
    std::string executable, bundle_id, build_id;
    std::uint64_t sequence = 0;
    Variant variant = Variant::Device;
    std::vector<std::string> orientations;  // empty: the default
    StoragePlist storage{};
};
[[nodiscard]] std::string info_plist(const Bundle& b);
// An Info.plist key a project package adds (ios.plist, manual 45): who brings it, the key, its value.
struct PlistEntry {
    std::string owner, key;
    core::json::Value value;
};
// The Info.plist with the packages' keys after the engine's; a key the engine writes or a usage key is refused naming the package.
[[nodiscard]] bool info_plist(const Bundle& b, std::span<const PlistEntry> extra, std::string& out, std::string& error);
// A package's Info.plist key against the allowlist (manual 45, "In an iOS bundle"): tier 1 plain keys, tier 2 keys the
// project grants by name (`grants`); usage texts, every engine key and the prefix Jage refused.
[[nodiscard]] bool check_package_plist_key(const PlistEntry& entry, std::span<const std::string> grants, std::string& error);
// Every key the engine's Info.plist can hold in any variant and condition.
[[nodiscard]] std::span<const std::string_view> engine_plist_keys() noexcept;
// A usage description key (NSCameraUsageDescription), and a use player.usage knows (camera).
[[nodiscard]] bool usage_key(std::string_view key) noexcept;
[[nodiscard]] bool known_use(std::string_view use) noexcept;
// The loose icon files of a device or simulator bundle (CFBundleIcons without an asset catalogue) and their pixel sizes.
struct IconFile {
    std::string_view name;
    std::uint32_t pixels;
};
[[nodiscard]] std::span<const IconFile> icon_files() noexcept;
// public.app-category.games or one of its kinds (action-games): the bundle declares Game Mode (GCSupportsGameMode, LSSupportsGameMode).
[[nodiscard]] bool games_category(std::string_view category) noexcept;
// The launch screen's display-encoded sRGB colour (0..1) from settings.splash (merged with profile_settings), after the style's overlay.
[[nodiscard]] std::array<double, 3> launch_background_color(const core::json::Value& project_settings, const core::json::Value* profile_settings = nullptr);
// The Contents.json of JageSplashBackground.colorset in Launch.xcassets (universal sRGB, no appearance override, alpha 1).
[[nodiscard]] std::string launch_color_set_json(std::array<double, 3> rgb);
// Compiles Assets.car holding JageSplashBackground for a device or simulator bundle through Xcode's actool (macOS only).
[[nodiscard]] bool compile_launch_color_catalog(Variant variant, std::array<double, 3> rgb, std::vector<std::uint8_t>& out, std::string& error);

// A property list in Apple's XML form, keys sorted: dict, array, string, integer, real, true, false (data and date as text).
[[nodiscard]] std::string plist_text(const core::json::Value& root);
[[nodiscard]] bool parse_plist(std::string_view text, core::json::Value& out, std::string& error);

// A development provisioning profile as `security cms -D` gives it.
struct Profile {
    std::string name, uuid, team, prefix, application_identifier, expiration;  // team: TeamIdentifier; prefix: ApplicationIdentifierPrefix; expiration 2026-11-18T12:00:00Z
    bool all_devices = false;
    std::vector<std::string> devices;       // ProvisionedDevices: UDIDs
    std::vector<std::string> certificates;  // DeveloperCertificates: the SHA-1 of each, upper-case hex as `security find-identity` prints it
    core::json::Value entitlements;
};
[[nodiscard]] bool read_profile(std::string_view plist, Profile& out, std::string& error);
// The profile signs `bundle_id` for `team` (empty: any) at `now_utc`; the error names what does not match.
[[nodiscard]] bool check_profile(const Profile& p, std::string_view bundle_id, std::string_view team, std::string_view now_utc, std::string& error);
// A development profile: its entitlements grant get-task-allow (true); an App Store or ad hoc distribution profile sets it false or leaves it out.
[[nodiscard]] bool grants_task_allow(const Profile& p);
// A development profile signs with an Apple Development identity and never a --release build (manual 28, "Platform signatures").
[[nodiscard]] bool check_profile_entitlements(const Profile& p, std::string_view identity_name, bool release, std::string& error);
// The identity's certificate is one the profile names; the device (a UDID) is one it provisions.
[[nodiscard]] bool check_profile_identity(const Profile& p, std::string_view identity_hash, std::string_view identity_name, std::string& error);
[[nodiscard]] bool check_profile_device(const Profile& p, std::string_view udid, std::string& error);
// The entitlements the bundle is signed with: the profile's, its wildcards made concrete for `bundle_id` as Xcode does.
[[nodiscard]] core::json::Value bundle_entitlements(const Profile& p, std::string_view bundle_id);

// A code signing identity of `security find-identity -v -p codesigning`.
struct Identity {
    std::string hash, name;  // the certificate's SHA-1 in upper-case hex, its common name
};
// The one identity `wanted` names: its SHA-1, its name or a part of the name; a name several certificates share is refused asking for the hash.
[[nodiscard]] bool find_identity(std::string_view listing, std::string_view wanted, Identity& found, std::string& error);

// The platform layer's last line of a run: "platform: jage_ios_main returned <code> (launch <nonce>)" at a line's start (manual 04, "iOS").
[[nodiscard]] std::string exit_line_text(int code, std::string_view nonce);
[[nodiscard]] bool exit_line(std::string_view text, std::string_view nonce, int& code) noexcept;
// A Mach-O image's (a universal file's arm64 slice's) LC_BUILD_VERSION platform and minimum system ("18.0"); false when it has none.
[[nodiscard]] bool macho_build_version(std::span<const std::uint8_t> bytes, std::uint32_t& platform, std::string& minimum);
// A Metal library's target from its header: the Mach-O platform number and the system's major version.
[[nodiscard]] bool metal_library_target(std::span<const std::uint8_t> bytes, std::uint32_t& platform, std::uint32_t& os_major) noexcept;

}  // namespace jage::build::ios

JAGE_FP_STRICT_END
