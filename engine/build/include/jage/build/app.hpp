#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::assets { struct IconPng; }

// A built game as an application: what names it in project.json "player", and the macOS bundle (manual 28, "The macOS application").
namespace jage::build {

// What names a game to the operating system, with the defaults of unset members filled in.
struct AppSettings {
    std::string name;        // player.product_name, else the project's name: the bundle, its executable, the Dock and the menu bar
    std::string company;     // player.company_name
    std::string version;     // player.version, "1.0" when unset
    bool version_set = false;  // project.json named a non-empty player.version
    std::string identifier;  // a macOS bundle's, and an iOS bundle's without one of its own: player.bundle_identifier, else a converted project's Standalone identifier, else com.<company or name>.<name>
    std::string category;    // player.category as an Apple application category, public.app-category.games when unset
    std::string copyright;   // player.copyright
    std::string icon;        // player.icon: a square image of at least 1024 pixels or an SVG, below the project; empty: the engine's icon
    std::vector<std::pair<std::string, std::string>> usage;  // player.usage: microphone, camera, local_network, photo_library, photo_album with the reason the system shows
    std::string android_package;  // player.android_package; empty: the bundle identifier made a Java package name
    std::string orientation;      // player.orientation: an Android screenOrientation; empty: unspecified
    bool android_kiosk = false;   // player.android_kiosk: the device-owner shell with lock task and HOME
    bool android_bundle = false;  // player.android_bundle: every Android build also writes the store bundle (manual 28, "Android store bundle")
    bool android_asset_packs = false;  // player.android_asset_packs: the bundle carries the packs in install-time asset packs at any size
    bool android_test_only = true;  // player.android_test_only: a --development APK carries android:testOnly; false leaves it off (a release APK never has it)
    std::string android_former_activity;  // player.android_former_activity: the full class name an earlier release's activity had, still startable; empty: none
    std::string android_admin_receiver;   // player.android_admin_receiver: the full class name of a kiosk's admin receiver; empty: the shell's own
    std::string android_data_folder;      // player.android_data_folder: the folder of the saves below the app's files; empty: jage-persistent
    std::string android_ar;       // player.android_ar: required or optional, an Android app with ARCore (manual 28, "ARCore"); empty: none
    std::string android_icon_foreground;  // player.android_icon_foreground: the adaptive icon's foreground, an image or SVG below the project (manual 28, "The adaptive icon"); empty: none
    std::string android_icon_background;  // player.android_icon_background: its background, an image or SVG below the project, or a colour as #RRGGBB; empty: none
    std::string android_icon_monochrome;  // player.android_icon_monochrome: its monochrome layer for themed icons (Android 13), an image or SVG below the project; empty: none
    std::vector<std::string> android_abis;  // player.android_abis: arm64-v8a, armeabi-v7a; empty: both
    std::string ios_ar;           // player.ios_ar: required or optional, an iOS app with ARKit (manual 28, "iOS"); empty: none
    bool keep_screen_on = false;  // player.keep_screen_on, else android_kiosk: the display stays lit while the game runs (manual 04, "Screen on")
    bool android_fullscreen = true;  // player.android_fullscreen: the Android activity hides the system bars and draws into the cutout (manual 04, "Full screen on Android")
    bool android_edge_touches = true;  // player.android_edge_touches: with android_fullscreen, a touch from the left or right edge reaches the game, not the back gesture
    bool speech = false;          // player.speech: the Android shell carries the system text-to-speech class and its service query (manual 04, "Text to speech")
    bool share = false;           // player.share: the Android shell carries the gallery and share sheet classes (manual 04, "Gallery and share sheet")
    bool haptics = false;         // player.haptics: the Android shell carries the vibrator class and VIBRATE, the iOS bundle JageHaptics (manual 04, "Device haptics")
    bool windows_10 = false;      // player.windows_10: a Windows game carries Microsoft's Direct3D 12 runtime and also runs on Windows 10 (manual 28, "Windows: what a build ships")
    std::string ios_bundle_id;    // player.ios.bundle_id: an iOS bundle's CFBundleIdentifier; empty: `identifier` (manual 28, "iOS")
    std::vector<std::string> orientations;  // player.orientations: portrait, portrait-upside-down, landscape-left, landscape-right; empty: both landscapes
    float drawable_scale = 1.0f;  // player.drawable_scale: iOS renders the frame at this share of the display's pixels per point, 0.25 to 1 (manual 04, "Drawable scale")
    float suspend_save_seconds = 2;  // player.suspend_save_seconds: the seconds Suspending handlers have, 0.1 to 30 (manual 26, "Suspend and resume")
    bool suspend_save_seconds_set = false;  // the project names it: only then app_settings_json writes it
    bool identifier_derived = false;                         // no identifier is set: it follows the company and the name
};
[[nodiscard]] bool read_app_settings(const core::json::Value& project_settings, std::string_view project_name, AppSettings& out, std::string& error);
// True for io.jage and io.jage.* (case-insensitive), reserved for the engine, launchers and the Android shell.
[[nodiscard]] bool is_reserved_jage_bundle_id(std::string_view id) noexcept;
// Apple CFBundleShortVersionString: one to three non-negative integers separated by periods (for example "1.0" or "1.2.3").
[[nodiscard]] bool valid_apple_version(std::string_view version) noexcept;
[[nodiscard]] bool check_apple_version(std::string_view version, std::string& error);
struct HardwareTestSettings {
    bool auto_tier = true;
    double target_fps = 60;
    [[nodiscard]] double budget_ms() const noexcept { return 1000.0 / target_fps; }
};
[[nodiscard]] bool read_hardware_test_settings(const core::json::Value& settings, HardwareTestSettings& out, std::string& error);
// An error in another field leaves the time readable. 2 s when unset.
[[nodiscard]] bool read_suspend_save_seconds(const core::json::Value& project_settings, float& seconds, bool& set, std::string& error);
[[nodiscard]] core::json::Value app_settings_json(const AppSettings& settings);
// The fields `set_app_setting` takes: product_name, company_name, version, bundle_identifier, category, copyright, icon, usage.<what>, android_package, orientation, android_kiosk, android_bundle, android_asset_packs, windows_10, android_test_only, android_former_activity, android_admin_receiver, android_data_folder, android_ar, android_icon_foreground, android_icon_background, android_icon_monochrome, android_abis, ios_ar, keep_screen_on, android_fullscreen, android_edge_touches, speech, share, haptics, ios.bundle_id, orientations, drawable_scale, suspend_save_seconds.
[[nodiscard]] std::span<const std::string_view> app_setting_fields() noexcept;
// Sets one field of project.json "player" (text, or the type read_app_settings takes: a number for drawable_scale and suspend_save_seconds); null removes it, and an error changes nothing.
[[nodiscard]] bool set_app_setting(core::json::Value& project_settings, std::string_view field, const core::json::Value& value, std::string& error);

// Apple bundle identifier rule used by player.bundle_identifier: two or more dot-separated parts of letters, digits and hyphens, non-reserved.
[[nodiscard]] bool valid_bundle_identifier(std::string_view id) noexcept;
// The file name of a game's bundle and program, one rule for every system: its name without the characters and device names Windows refuses, at most 200 bytes.
[[nodiscard]] std::string app_file_name(std::string_view name);
// The program of a build that is a plain folder: that name with .exe on Windows; elsewhere with .bin when the folder holds another file of the name.
[[nodiscard]] std::string app_program_file(std::string_view name, std::string_view platform);
// The principal class of a screensaver bundle (engine/player/app/saver_macos.mm), which the system's screensaver host instantiates.
inline constexpr std::string_view kSaverClass = "JageSaverView";
// The macOS runtime's screensaver program (engine/player/app/saver_macos.mm): only a <Name>.saver carries it.
inline constexpr std::string_view kSaverProgram = "jage-player-saver";
// The layout file of a --screensaver build: its application, started as itself, hands the game --screensaver-app (manual 26).
inline constexpr std::string_view kScreensaverMarker = "screensaver.json";
// The bundle's Info.plist as XML, keys sorted: CFBundleVersion is the release number, JageBuildId the build id's first 12 digits.
[[nodiscard]] std::string info_plist(const AppSettings& settings, std::string_view executable, std::uint64_t sequence, std::string_view build_id, std::string_view minimum_system, bool screensaver = false);
// The bundle's icon as .icns with every size macOS draws: the project's icon scaled down, or the engine's own.
[[nodiscard]] bool app_icon_icns(std::string_view project, const AppSettings& settings, std::vector<std::uint8_t>& out, std::string& error);
// The icon as PNGs of the given sizes: the project's icon scaled down or rasterised, or the engine's own.
[[nodiscard]] bool app_icon_pngs(std::string_view project, const AppSettings& settings, std::span<const std::uint32_t> sizes, std::vector<assets::IconPng>& out, std::string& error);
// A square image or SVG at `path` below the project as PNGs of the given sizes, as player.icon is: an image of at least `minimum` pixels is scaled down, an SVG
// rasterised per size. `key` is the setting in an error and `noun` what the file is called there ("icon", "layer").
[[nodiscard]] bool app_icon_source_pngs(std::string_view project, std::string_view key, std::string_view noun, std::string_view path, std::uint32_t minimum,
                                        std::span<const std::uint32_t> sizes, std::vector<assets::IconPng>& out, std::string& error);
// True for a colour as the adaptive icon's background takes it: # and six hexadecimal digits.
[[nodiscard]] bool valid_icon_colour(std::string_view text) noexcept;
// The macOS version a Mach-O program asks for (LC_BUILD_VERSION, "15.0"); empty when the bytes are no Mach-O program for macOS.
[[nodiscard]] std::string macho_minimum_system(std::span<const std::uint8_t> bytes);
// The LSMinimumSystemVersion of a bundle whose executable is `bytes`: its Mach-O minimum, else the engine's Metal floor.
[[nodiscard]] std::string bundle_minimum_system(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool is_macho(std::span<const std::uint8_t> bytes) noexcept;

// The folder that holds a build's manifest.json: `build`, or Contents/Resources of the application bundle `build` is or holds.
[[nodiscard]] std::string layout_directory(std::string_view build);
// The bundle (<Name>.app, or a screensaver's <Name>.saver) a layout folder is the Contents/Resources of; empty for a plain folder.
[[nodiscard]] std::string bundle_of_layout(std::string_view layout);
// The unpacked APK (<out>/apk) a layout folder is the assets/ of; empty for any other folder.
[[nodiscard]] std::string apk_tree_of_layout(std::string_view layout);
// The layout of an app the system installed as a package (platform::package_roots, an APK's assets): true for that folder.
[[nodiscard]] bool installed_package_layout(std::string_view layout);
// Where a file the manifest lists lies: below the layout, an APK's ../lib/<abi>/<file> in the package's mounted libraries.
[[nodiscard]] std::string listed_file_path(std::string_view layout, std::string_view listed);
// A built player's layout: the installed package's, else beside its executable, or Contents/Resources of the bundle the executable runs from.
[[nodiscard]] std::string player_layout_directory(std::string_view executable_directory);

// The executable's file name a bundle's Info.plist names (CFBundleExecutable).
[[nodiscard]] bool bundle_executable(std::string_view app, std::string& name, std::string& error);
// Signs a bundle with codesign under `identity` ("-": ad hoc). `skipped` names why nothing was signed: another OS, a stand-in executable.
[[nodiscard]] bool sign_app_bundle(std::string_view app, std::string_view identity, std::string& skipped, std::string& error);
// After a bundle's manifest or player changed: its build id, engine and oldest macOS into Info.plist, then its seal again (ad hoc, or with an identity when its manifest marks its code signed).
// `seal_follows`: the build seals the bundle next with its own options, so an identity's seal is left to it.
[[nodiscard]] bool finish_app_bundle(std::string_view app, std::string_view build_id, bool seal_follows, std::vector<std::string>& warnings, std::string& error);

}  // namespace jage::build

JAGE_FP_STRICT_END
