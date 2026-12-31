#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/zip.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"

// An Android client as an APK, packed, aligned and signed with the Android SDK's tools and no Gradle (manual 28, "Android").
namespace jage::build::android {

inline constexpr int kMinSdk = 25;
inline constexpr int kTargetSdk = 36;
inline constexpr std::string_view kBuildTools = "36.0.0";
inline constexpr std::string_view kPlatform = "android-36";
inline constexpr std::string_view kPlatformVersion = "36.2";  // the module's platform part: kPlatform's API level, then its Pkg.Revision
inline constexpr std::string_view kPlatformTools = "37.0.3";  // adb
inline constexpr std::string_view kNdk = "30.0.16248370";     // JAGE_ANDROID_NDK_VERSION of cmake/JageAndroidToolchain.cmake
inline constexpr std::string_view kJdk = "25.0.5.1+2";        // Eclipse Temurin: the release file's JAVA_VERSION before the +, SEMANTIC_VERSION whole
inline constexpr std::string_view kSdkLicence = "android-sdk-license";
inline constexpr std::string_view kRepositoryManifest = "https://dl.google.com/android/repository/repository2-3.xml";
#if defined(__arm__)
inline constexpr std::string_view kAbi = "armeabi-v7a";
#else
inline constexpr std::string_view kAbi = "arm64-v8a";
#endif
inline constexpr std::array<std::string_view, 2> kAbis = {"arm64-v8a", "armeabi-v7a"};
inline constexpr std::uint64_t kLibraryAlignment = 16384;     // zipalign -P 16 and arm64-v8a ELF LOAD alignment
inline constexpr std::uint64_t kArm32LibraryAlignment = 4096;  // armeabi-v7a ELF LOAD and RELRO alignment
inline constexpr std::string_view kActivity = "io.jage.shell.JageActivity";
inline constexpr std::string_view kDeviceAdmin = "io.jage.shell.JageDeviceAdminReceiver";  // a kiosk's admin receiver without player.android_admin_receiver
inline constexpr std::string_view kBootReceiver = "io.jage.shell.JageBootReceiver";
inline constexpr std::string_view kSpeechClass = "io.jage.shell.JageSpeech";  // player.speech: the native side's text-to-speech
inline constexpr std::string_view kShareClass = "io.jage.shell.JageShare";  // player.share: the gallery and the share sheet
inline constexpr std::string_view kShareProvider = "io.jage.shell.JageShareProvider";  // player.share: serves a sheet's files
inline constexpr std::string_view kHapticsClass = "io.jage.shell.JageHaptics";  // player.haptics: the device's vibrator
inline constexpr std::string_view kPlayerLibrary = "libjage_player.so";  // the library the activity loads (android.app.lib_name jage_player)
inline constexpr std::string_view kAssetIndex = "jage-assets.idx";
inline constexpr std::string_view kDebugKeystore = codesign::kAndroidDebugKeystore;
inline constexpr std::string_view kTreeFolder = "apk";        // <out>/apk: assets/ (the layout) and lib/<abi>/ as they go into the APK
inline constexpr std::string_view kWorkFolder = "apk-work";   // <out>/apk-work: the tools' inputs and outputs
inline constexpr std::string_view kArCoreFolder = "arcore";  // <runtime>/arcore: the ARCore SDK's libraries, classes, resources and licence
inline constexpr std::array<std::string_view, 2> kArCoreLibraries = {"libarcore_sdk_c.so", "libarcore_sdk_jni.so"};
inline constexpr std::string_view kValidationFolder = "vulkan-validation";  // <runtime>/vulkan-validation: the Khronos validation layer and its licence
inline constexpr std::string_view kValidationLayer = "libVkLayer_khronos_validation.so";  // what a development APK packs into lib/arm64-v8a
inline constexpr std::array<std::string_view, 2> kArModes = {"required", "optional"};
inline constexpr std::array<std::string_view, 16> kOrientations = {"unspecified", "behind", "landscape", "portrait", "reverseLandscape", "reversePortrait", "sensorLandscape", "sensorPortrait",
                                                                     "userLandscape", "userPortrait", "sensor", "fullSensor", "nosensor", "user", "fullUser", "locked"};

// player.android_java (manual 28, "A project's own Java") or a package's android_java (manual 39, "A package's Android Java"): one
// owner's Java sources, class jars, manifest parts and resources, every path relative to the owner's root.
struct ProjectJava {
    std::string name;                    // the package's name; empty: the project
    std::string root;                    // the owner's folder; empty: the build's project
    std::vector<std::string> sources;    // every .java below the source folders, relative to the owner, sorted
    std::vector<std::string> classes;    // the class each source declares (package.File), parallel to sources
    std::vector<std::string> libraries;  // class jars, relative to the owner, sorted
    std::string resources;               // an aapt2 resource folder relative to the owner; empty: none
    std::vector<std::string> resource_files;  // relative to that folder, sorted
    // the fragments' text with ${applicationId} replaced, and their paths relative to the owner for the errors
    std::string manifest_top, manifest_application, manifest_activity;
    std::string manifest_top_path, manifest_application_path, manifest_activity_path;
    std::vector<std::pair<std::string, std::string>> activity_attributes;  // android:<name> on the shell's activity, sorted by name
    [[nodiscard]] bool empty() const noexcept {
        return sources.empty() && libraries.empty() && resource_files.empty() && manifest_top.empty() && manifest_application.empty() && manifest_activity.empty() && activity_attributes.empty();
    }
};

// What the manifest says: from project.json "player" and the build's options.
struct ApkSettings {
    bool framework_backup = false;
    std::string package;               // player.android_package, else derived from the bundle identifier
    std::string label;                 // the product name
    std::string version_name;          // player.version
    std::uint64_t version_code = 1;    // --sequence, 1 when it is 0
    std::string orientation = "unspecified";  // player.orientation
    std::array<std::uint8_t, 3> background = {5, 7, 10};  // the splash's background_color: the window until the first frame
    bool debuggable = false;           // a development build
    bool kiosk = false;                // player.android_kiosk
    bool test_only = true;             // player.android_test_only: a debuggable (development) build carries android:testOnly
    std::string former_activity;       // player.android_former_activity: the full name of an alias of the activity; empty: none
    std::string admin_receiver{kDeviceAdmin};  // player.android_admin_receiver: the full name of a kiosk's admin receiver
    std::string data_folder{platform::kPersistentFolder};  // player.android_data_folder: the folder of the saves below files
    bool keep_screen_on = false;       // player.keep_screen_on: the activity keeps the screen on from its creation
    bool fullscreen = true;            // player.android_fullscreen: the shell hides the system bars and draws into the cutout
    bool edge_touches = true;          // player.android_edge_touches: with fullscreen, the window's edges excluded from the back gesture
    bool speech = false;               // player.speech: JageSpeech in the shell and the TTS_SERVICE query in the manifest
    bool share = false;                // player.share: JageShare, its provider, the activity's permission dialog and the storage permission up to API 28
    bool haptics = false;              // player.haptics: JageHaptics and the VIBRATE permission
    std::string ar;                    // player.android_ar: "required" or "optional" adds ARCore's entries; empty: no AR
    std::string arcore_min_apk_version;  // the ARCore AAR's com.google.ar.core.min_apk_version, from the runtime's arcore/arcore.json
    ProjectJava java;                  // player.android_java, read by read_project_java
    std::vector<ProjectJava> package_java;  // each package's android_java in the project's declared order, merged after the project's
};

[[nodiscard]] bool valid_package(std::string_view package);
// The package a project gets without player.android_package: the bundle identifier with every part made a Java identifier.
[[nodiscard]] std::string package_from_identifier(std::string_view identifier);
[[nodiscard]] bool read_apk_settings(const core::json::Value& project_settings, const AppSettings& app, std::uint64_t sequence, bool development, ApkSettings& out, std::string& error);
// player.android_java of the project at `root` for the app `package`: every path inside the project with no link on the way, the fragments
// and resources checked against the engine's own entries, a source of the shell's package refused; absent or {} leaves `out` empty.
[[nodiscard]] bool read_project_java(const core::json::Value& project_settings, std::string_view root, std::string_view package, ProjectJava& out, std::string& error);
// package.json android_java of the package `name` at `root`, by the same rules with every path inside the package.
[[nodiscard]] bool read_package_java(const core::json::Value& android_java, std::string_view root, std::string_view name, std::string_view package, ProjectJava& out, std::string& error);
// The project's part, then each package's, in their order.
[[nodiscard]] std::vector<const ProjectJava*> java_owners(const ApkSettings& s);
// A class (source or jar entry), resource, top-level manifest element or activity attribute that two parts define fails, naming both owners.
[[nodiscard]] bool check_java_owners(const ApkSettings& s, std::string_view project, std::string& error);
// The package a Java source declares, empty for the default package.
[[nodiscard]] std::string java_package(std::string_view source);
[[nodiscard]] std::string manifest_xml(const ApkSettings& s);
// ARCore's manifest entries for an AR app: the camera permission, the AR feature (required only), the queries, the meta-data and the
// SDK's install activity; `top` goes before the application element, `application` inside it.
struct ArCoreManifest { std::string top, application; };
[[nodiscard]] ArCoreManifest arcore_manifest(const ApkSettings& s);
// res/mipmap-anydpi-v26/ic_launcher.xml: the <adaptive-icon> of player.android_icon_foreground and _background with the monochrome layer when set (manual 28, "The adaptive icon"); empty without a foreground and a background
[[nodiscard]] std::string adaptive_icon_xml(const AppSettings& app);
// res/values/ic_launcher_background.xml: the colour of a background that names one (#RRGGBB); empty when the background is an image or the app has no adaptive icon
[[nodiscard]] std::string adaptive_icon_colour_xml(const AppSettings& app);
[[nodiscard]] std::string theme_xml(const ApkSettings& s);
// res/values-v31/themes.xml: Android 12 and newer start on the splash colour with no icon (windowSplashScreenBackground, a transparent windowSplashScreenAnimatedIcon).
[[nodiscard]] std::string theme_v31_xml(const ApkSettings& s);
[[nodiscard]] std::string backup_xml(const ApkSettings& s, bool extraction);
[[nodiscard]] std::string device_admin_xml(const ApkSettings& s);
[[nodiscard]] std::string device_owner_command(const ApkSettings& s, std::string_view serial = {});
struct JavaSource { std::string file, text; };
// The shell template's lines without the "// @jage <features>" ... "// @jage end" blocks whose features (kiosk, ar, screen, permission, fullscreen, edges) the app lacks.
[[nodiscard]] bool shell_blocks(std::string_view text, bool kiosk, bool ar, bool screen, bool permission, bool fullscreen, bool edges, std::string& out, std::string& error);
// The Java sources of the app's shell: the activity for its settings, JageCallback, the kiosk's receivers, the speech, share and haptics classes; empty when the template is malformed.
[[nodiscard]] std::vector<JavaSource> shell_sources(const ApkSettings& s);
// The asset index: every path below assets/, sorted, one per line with a line feed after each.
[[nodiscard]] std::string asset_index(std::vector<std::string> paths);

// The APK is a zip of the build's writer, its reader the zip tree (jage/build/zip.hpp).
using build::write_zip;
using build::ZipEntry;
using ApkTree = build::ZipTree;
// The APK's entry order: AndroidManifest.xml, classes.dex, classes2.dex and on by number, resources.arsc, then res/, lib/, assets/ and the rest, each by name.
[[nodiscard]] bool apk_entry_before(std::string_view a, std::string_view b) noexcept;
// An entry the APK stores uncompressed: native libraries (loaded from the APK), resources.arsc (API 30), packs (read in place) and the media aapt2 never compresses.
[[nodiscard]] bool stored_entry(std::string_view name) noexcept;

// The parts of the Android module, pinned per host in android_tool_pins.inc (manual 28, "Platform modules").
[[nodiscard]] std::span<const ToolPart> tool_parts() noexcept;
[[nodiscard]] const ToolPart* tool_part(std::string_view id) noexcept;
[[nodiscard]] std::span<const ToolLicence> tool_licences() noexcept;

// Where a tool was found: the option, the Android module's tool home, the environment.
inline constexpr std::string_view kFromOption = "option", kFromModule = "module", kFromEnvironment = "environment";
// The SDK and JDK tools at the pinned versions; `missing` names what is not there and how to provide it.
struct Tools {
    std::string sdk, build_tools, android_jar, aapt2, zipalign, d8_jar, apksigner_jar;
    std::string jdk, java, javac, keytool, jarsigner;
    std::string sdk_source, jdk_source;
    std::vector<std::pair<std::string, std::string>> environment;  // what every tool's run replaces: child_environment's secrets
};
// --sdk and --jdk, else the module's parts in `tool_home` that pass the quick check (empty: none), else ANDROID_HOME and JAVA_HOME.
[[nodiscard]] bool find_tools(std::string_view sdk_option, std::string_view jdk_option, std::string_view tool_home, Tools& out, std::string& missing);

// The NDK of an Android client's C# (manual 22): <sdk option>/ndk/<version>, the module's when its quick check passes, ANDROID_NDK_ROOT,
// ANDROID_NDK_HOME, <ANDROID_HOME>/ndk/<version>; Pkg.BaseRevision must be `version`, the runtime's; clang and llvm-objcopy are this host's.
struct Ndk {
    std::string root, version, clang, objcopy, source;
};
[[nodiscard]] bool find_ndk(std::string_view sdk_option, std::string_view version, std::string_view tool_home, Ndk& out, std::string& error);
// The library an Android client's C# ships as in lib/<abi>: the system loads only lib<name>.so from there.
inline constexpr std::string_view kGameLibrary = "libJageGame.so";
// A C# game's library on Android: the export that starts .NET's cryptography over Java and the pack's Java classes it calls (manual 22, "Android").
inline constexpr std::string_view kGameJavaLoad = "JNI_OnLoad";
inline constexpr std::string_view kDotnetJavaClasses = "libSystem.Security.Cryptography.Native.Android.jar";
// What .NET's OpenSSL shim logs before it ends the process on a system without libssl, which Android is.
inline constexpr std::string_view kOpenSslAbortText = "No usable version of libssl was found";

// True for a supported Android ABI (arm64-v8a or armeabi-v7a).
[[nodiscard]] bool valid_abi(std::string_view abi) noexcept;
// Identifies the Android ABI of a little-endian ELF shared object from its header (arm64-v8a or armeabi-v7a).
[[nodiscard]] bool elf_abi(std::span<const std::uint8_t> elf, std::string& abi, std::string& error);
// The paths of player.native_libraries for one Android ABI (build::native_libraries, manual 28); default overload checks arm64-v8a.
[[nodiscard]] bool native_libraries(const core::json::Value& project_settings, std::string_view root, std::vector<std::string>& out, std::string& error);
[[nodiscard]] bool native_libraries(const core::json::Value& project_settings, std::string_view root, std::string_view abi, std::vector<std::string>& out, std::string& error);
// A shared object for lib/<abi>: named lib<name>.so, matching class/machine and LOAD/RELRO alignment (16 KiB arm64-v8a, 4 KiB armeabi-v7a).
[[nodiscard]] bool check_native_library(std::span<const std::uint8_t> elf, std::string_view name, std::string& error);
[[nodiscard]] bool check_native_library(std::span<const std::uint8_t> elf, std::string_view name, std::string_view abi, std::string& error);

// The signing key: a keystore through options with its password from an environment variable or a file, else the debug key.
struct Signing {
    std::string keystore, alias;
    std::string password_env, password_file;
    [[nodiscard]] bool release() const noexcept { return !keystore.empty(); }
};
[[nodiscard]] bool check_signing(const Signing& s, std::string& error);
// The variables a child of the build gets empty: the manifest signing seed and the keystore's password variable (manual 28, "Android store bundle").
[[nodiscard]] std::vector<std::pair<std::string, std::string>> child_environment(const Signing& s);
// A keystore signs a product, and a product's player trusts a release key: one that trusts the development key takes the intent's arguments from
// any app (manual 04, "Entry"), so --keystore is refused for a build without a release key.
[[nodiscard]] bool check_keystore_trust(const Signing& s, bool release_key, std::string& error);

// The store bundle (manual 28, "Android store bundle"): bundletool builds it from the build's module zips, the build rewrites and signs it.
inline constexpr std::string_view kBundletool = "1.18.3";
inline constexpr std::string_view kBundletoolSha256 = "a099cfa1543f55593bc2ed16a70a7c67fe54b1747bb7301f37fdfd6d91028e29";  // bundletool-all-1.18.3.jar
inline constexpr std::string_view kBundleFolder = "bundle";   // <out>/apk-work/bundle: the module zips, the config, bundletool's output
inline constexpr std::string_view kAssetPack = "jage_packs";  // the asset pack modules: jage_packs, jage_packs_2, ...
inline constexpr std::string_view kTextureAssetPack = "jage_textures";  // TCF-targeted texture pack module (#tcf_astc, #tcf_etc2, fallback)
// Google Play's limits on the compressed download size, in decimal units; raw sizes bound them from above.
struct BundleLimits {
    std::uint64_t base = 500'000'000, asset_pack = 1'500'000'000, install_time = 4'000'000'000;
    std::size_t asset_packs = 100;
};
inline constexpr std::string_view kBundletoolJar = "bundletool-all-1.18.3.jar";
// bundletool: the option, else JAGE_BUNDLETOOL, else the module's part bundletool in `tool_home`; a relative name is resolved against the working
// directory, `jar` is the absolute file that was hashed and runs, its SHA-256 `sha256`. `missing` names what is wrong and how to get the release.
[[nodiscard]] bool find_bundletool(std::string_view option, std::string_view tool_home, std::string& jar, std::string& missing, std::string_view sha256 = kBundletoolSha256);
// --bundle-signer: apksigner (the default, the bytes repeat) or jarsigner (the JDK's, Google's documented command, the signing time in the signature).
inline constexpr std::string_view kBundleSigners[] = {"apksigner", "jarsigner"};
// The refusal of a --release bundle without --keystore: the store takes the upload key's signature, the debug key signs test and development bundles.
inline constexpr std::string_view kReleaseBundleKey = "a --release bundle is signed with the upload key: pass --keystore <file> (the debug key signs test and --development bundles only)";
// One module of the bundle: its name and the indices of the assets it carries (into the span plan_bundle_modules was given).
struct BundleModule {
    std::string name;
    std::vector<std::size_t> assets;
    std::uint64_t raw = 0;
    bool targeted_textures = false;
};
// The base module first, then the asset packs in name order: packs (assets/packs/*.jagepack) leave the base module when `asset_packs`
// is set or when the base module would pass limits.base; anything over one of Play's limits is refused by name.
[[nodiscard]] bool plan_bundle_modules(std::span<const ZipEntry> assets, std::uint64_t base_other, bool asset_packs, const BundleLimits& limits,
                                       std::vector<BundleModule>& out, std::string& error);
// bundletool's --config: the ABI split off (the player maps its libraries from the base APK), libraries stored and 16 KB aligned, and
// each path of `stored` (an entry the APK stores, by stored_entry) kept stored in the APKs made from the bundle.
[[nodiscard]] std::string bundle_config_json(std::span<const std::string> stored, bool texture_targeting = false);
// The manifest of an install-time asset pack of the app.
[[nodiscard]] std::string asset_pack_manifest_xml(const ApkSettings& s, std::string_view pack);
struct BundleJob {
    std::string bundletool;  // the checked jar, absolute; empty: no bundle
    std::string aab_name;    // <product>.aab
    bool asset_packs = false;  // player.android_asset_packs
    BundleLimits limits;
    std::string sha256 = std::string(kBundletoolSha256);  // the jar's hash, checked again right before it runs
    bool jarsigner = false;  // --bundle-signer jarsigner
};
struct AssetPackResult {
    std::string name;
    std::uint64_t size = 0, files = 0;
};
struct BundleResult {
    std::string aab, key;  // key: "debug" or "release"
    std::string signer;    // apksigner or jarsigner
    std::uint64_t size = 0, base_size = 0;  // the bundle's bytes, the base module's compressed bytes in it
    std::vector<AssetPackResult> asset_packs;
    std::uint64_t milliseconds = 0;  // the bundle step's wall time
};

struct ApkJob {
    Tools tools;
    Signing signing;
    ApkSettings settings;
    std::string project;   // for the icon
    AppSettings app;
    std::string out;       // the build's --out
    std::string apk_name;  // <product>.apk
    std::string arcore;    // an AR app: the runtime's arcore folder, whose classes and resources join the shell's; empty otherwise
    std::string dotnet_classes;  // a C# app: the jar of kDotnetJavaClasses, dexed beside the shell; empty otherwise
    BundleJob bundle;      // the store bundle beside the APK when bundle.bundletool is set
};
struct ApkResult {
    std::string apk;
    std::uint64_t size = 0;
    std::string key;       // "debug" or "release"
    std::uint64_t assets = 0, libraries = 0;
    std::uint64_t dex_files = 0;  // classes.dex and the further ones d8 wrote
    BundleResult bundle;   // filled when the job asked for the bundle
};
// what prepare_package made once for package_apk and package_bundle: the sorted payload and the link outputs
struct PackageInputs {
    std::vector<ZipEntry> entries;
    std::vector<std::string> link_inputs;
    std::uint64_t assets = 0, libraries = 0, dex_files = 0;
};
// Prepares the manifest, linked resources, dex and payload entries once for the APK and bundle.
[[nodiscard]] bool prepare_package(const ApkJob& job, PackageInputs& out, std::string& error);
// Writes, aligns and signs the APK from prepared entries, then makes the bundle when requested.
[[nodiscard]] bool package_apk(const ApkJob& job, const PackageInputs& in, ApkResult& out, std::string& error);
// Makes the bundle from the same prepared entries and resource arguments as the APK.
[[nodiscard]] bool package_bundle(const ApkJob& job, const PackageInputs& in, BundleResult& out, std::string& error);

// Mounts the package's native libraries at platform::package_roots().libraries; true with nothing to do where the app is no package.
[[nodiscard]] bool mount_package_libraries(std::string& error);
// Why a runtime whose C# compiles for a linux-bionic RID is refused: its cryptography ends the process on a device.
[[nodiscard]] std::string bionic_rid_refusal(std::string_view rid, std::string_view runtime);
// A compiled C# game library before it is packed: refused when it holds .NET's OpenSSL shim, whose first use ends the process on Android.
[[nodiscard]] bool check_game_library(const std::string& file, std::string& error);
// jage verify <apk>: the APK checked as the device's player reads it, its assets as the layout and its libraries in the package,
// each library also on a 16 KiB boundary of the package, where the linker maps it from.
[[nodiscard]] bool verify_package(std::string_view apk, std::string_view public_key, VerifyReport& out, std::string& error);

}  // namespace jage::build::android
