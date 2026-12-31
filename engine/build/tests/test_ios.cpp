// The iOS exporter on the host (manual 28, "iOS"): Info.plist, the bundle identifier, the orientations, the provisioning profile, the identity, the refusals.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "exporters/ios/ios_internal.hpp"
#include "layout_paths.hpp"
#include "jage/build/android.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/ios.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/assets/packages.hpp"
#include "jage/core/version.hpp"
#include "jage/scene/project.hpp"
#include "jage/splash/splash.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace i = jage::build::ios;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

// A part that needs Xcode's tools or a Mach-O executable: true on macOS, elsewhere one line that names it (ios_host.cmake counts them).
bool macos_part(std::string_view what) {
    if (b::host_platform() == "macos") return true;
    std::printf("    skipped: %s (macOS only)\n", std::string(what).c_str());
    return false;
}

i::Bundle sample(i::Variant v) {
    i::Bundle bundle;
    bundle.app.name = "Tide & Line";
    bundle.app.version = "2.1";
    bundle.app.category = "public.app-category.games";
    bundle.executable = "Tide & Line";
    bundle.bundle_id = "de.silentfuture.tideline";
    bundle.build_id = "0123456789abcdef";
    bundle.sequence = 7;
    bundle.variant = v;
    return bundle;
}

const std::string kDevicePlist = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleDisplayName</key>
	<string>Tide &amp; Line</string>
	<key>CFBundleExecutable</key>
	<string>Tide &amp; Line</string>
	<key>CFBundleIcons</key>
	<dict>
		<key>CFBundlePrimaryIcon</key>
		<dict>
			<key>CFBundleIconFiles</key>
			<array>
				<string>AppIcon60x60</string>
			</array>
		</dict>
	</dict>
	<key>CFBundleIcons~ipad</key>
	<dict>
		<key>CFBundlePrimaryIcon</key>
		<dict>
			<key>CFBundleIconFiles</key>
			<array>
				<string>AppIcon60x60</string>
				<string>AppIcon76x76</string>
				<string>AppIcon83.5x83.5</string>
			</array>
		</dict>
	</dict>
	<key>CFBundleIdentifier</key>
	<string>de.silentfuture.tideline</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>Tide &amp; Line</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>2.1</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>iPhoneOS</string>
	</array>
	<key>CFBundleVersion</key>
	<string>7</string>
	<key>GCSupportsGameMode</key>
	<true/>
	<key>ITSAppUsesNonExemptEncryption</key>
	<true/>
	<key>JAGEEngine</key>
	<string>JAGE Engine</string>
	<key>JAGEEngineVersion</key>
	<string>)" + std::string(jage::core::version_string()) + R"(</string>
	<key>JageBuildId</key>
	<string>0123456789ab</string>
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.games</string>
	<key>LSRequiresIPhoneOS</key>
	<true/>
	<key>LSSupportsGameMode</key>
	<true/>
	<key>MinimumOSVersion</key>
	<string>18.0</string>
	<key>UIApplicationSceneManifest</key>
	<dict>
		<key>UIApplicationSupportsMultipleScenes</key>
		<false/>
	</dict>
	<key>UIApplicationSupportsIndirectInputEvents</key>
	<true/>
	<key>UIDeviceFamily</key>
	<array>
		<integer>1</integer>
		<integer>2</integer>
	</array>
	<key>UILaunchScreen</key>
	<dict>
		<key>UIColorName</key>
		<string>JageSplashBackground</string>
	</dict>
	<key>UIRequiredDeviceCapabilities</key>
	<array>
		<string>arm64</string>
		<string>metal</string>
	</array>
	<key>UIRequiresFullScreen</key>
	<true/>
	<key>UIRequiresFullScreenIgnoredStartingWithVersion</key>
	<string>28</string>
	<key>UISupportedInterfaceOrientations</key>
	<array>
		<string>UIInterfaceOrientationLandscapeLeft</string>
		<string>UIInterfaceOrientationLandscapeRight</string>
	</array>
	<key>UISupportedInterfaceOrientations~ipad</key>
	<array>
		<string>UIInterfaceOrientationLandscapeLeft</string>
		<string>UIInterfaceOrientationLandscapeRight</string>
	</array>
</dict>
</plist>
)";

// A development profile as `security cms -D` prints it: dates, data and nested dictionaries.
// Its one certificate is the three bytes "abc", whose SHA-1 is kCertificate.
constexpr std::string_view kCertificate = "A9993E364706816ABA3E25717850C26C9CD0D89D";
std::string profile_text(std::string_view app_id, std::string_view expires, std::string_view prefix = "AB12CD34EF") {
    return std::string(R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>AppIDName</key>
	<string>Tide &amp; Line</string>
	<key>ApplicationIdentifierPrefix</key>
	<array>
		<string>)" + std::string(prefix) + R"(</string>
	</array>
	<key>CreationDate</key>
	<date>2026-11-18T10:00:00Z</date>
	<key>DeveloperCertificates</key>
	<array>
		<data>
		YWJj
		</data>
	</array>
	<key>Entitlements</key>
	<dict>
		<key>application-identifier</key>
		<string>)") + std::string(app_id) + R"(</string>
		<key>com.apple.developer.team-identifier</key>
		<string>AB12CD34EF</string>
		<key>get-task-allow</key>
		<true/>
		<key>keychain-access-groups</key>
		<array>
			<string>)" + std::string(prefix) + R"(.*</string>
			<string>AB12CD34EF.de.silentfuture.shared</string>
		</array>
	</dict>
	<key>ExpirationDate</key>
	<date>)" + std::string(expires) + R"(</date>
	<key>Name</key>
	<string>Tide Line Development</string>
	<key>ProvisionedDevices</key>
	<array>
		<string>00008112-001A2B3C4D5E6F70</string>
	</array>
	<key>TeamIdentifier</key>
	<array>
		<string>AB12CD34EF</string>
	</array>
	<key>TimeToLive</key>
	<integer>365</integer>
	<key>UUID</key>
	<string>6c8f9a3e-1111-2222-3333-444455556666</string>
	<key>Version</key>
	<integer>1</integer>
</dict>
</plist>
)";
}

}  // namespace

// Info.plist of a device bundle byte for byte; the simulator's and Mac Catalyst's differ where their systems do.
JAGE_TEST(ios, the_info_plist_of_each_variant) {
    JAGE_CHECK(i::info_plist(sample(i::Variant::Device)) == kDevicePlist);
    const std::string sim = i::info_plist(sample(i::Variant::Simulator));
    JAGE_CHECK(has(sim, "<string>iPhoneSimulator</string>") && !has(sim, "<string>iPhoneOS</string>") && has(sim, "<key>MinimumOSVersion</key>\n\t<string>18.0</string>") &&
               has(sim, "<key>UILaunchScreen</key>\n\t<dict>\n\t\t<key>UIColorName</key>\n\t\t<string>JageSplashBackground</string>\n\t</dict>"));
    const std::string mac = i::info_plist(sample(i::Variant::Catalyst));
    JAGE_CHECK(has(mac, "<string>MacOSX</string>") && has(mac, "<key>UIDeviceFamily</key>\n\t<array>\n\t\t<integer>6</integer>\n\t</array>") && has(mac, "<key>LSMinimumSystemVersion</key>\n\t<string>15.0</string>"));
    JAGE_CHECK(has(mac, "<key>CFBundleIconFile</key>\n\t<string>AppIcon</string>") && !has(mac, "MinimumOSVersion") && !has(mac, "UISupportedInterfaceOrientations") && !has(mac, "UILaunchScreen") && has(mac, "UIApplicationSupportsMultipleScenes") && has(mac, "<key>UIApplicationSupportsIndirectInputEvents</key>\n\t<true/>"));
    // the same bundle twice gives the same text, and the text reads back as the same property list
    j::Value parsed;
    std::string error;
    JAGE_CHECK(i::info_plist(sample(i::Variant::Device)) == i::info_plist(sample(i::Variant::Device)) && i::parse_plist(kDevicePlist, parsed, error));
    JAGE_CHECK(parsed.find("CFBundleExecutable")->as_string() == "Tide & Line" && parsed.find("UIDeviceFamily")->as_array().size() == 2 && i::plist_text(parsed) == kDevicePlist);
    // the icons the plist names are the files the bundle holds
    JAGE_CHECK(i::icon_files().size() == 4 && i::icon_files()[0].name == "AppIcon60x60@2x.png" && i::icon_files()[0].pixels == 120 && i::icon_files()[3].pixels == 167);
}

// A games category declares Game Mode on every variant; another category names itself and declares none.
JAGE_TEST(ios, the_game_mode_keys_follow_the_category) {
    for (const i::Variant v : {i::Variant::Device, i::Variant::Simulator, i::Variant::Catalyst}) {
        i::Bundle bundle = sample(v);
        bundle.app.category = "public.app-category.strategy-games";
        const std::string games = i::info_plist(bundle);
        JAGE_CHECK(has(games, "<key>GCSupportsGameMode</key>\n\t<true/>") && has(games, "<key>LSSupportsGameMode</key>\n\t<true/>") && has(games, "<key>LSApplicationCategoryType</key>\n\t<string>public.app-category.strategy-games</string>"));
        bundle.app.category = "public.app-category.navigation";
        const std::string other = i::info_plist(bundle);
        JAGE_CHECK(!has(other, "GameMode") && has(other, "<string>public.app-category.navigation</string>"));
    }
    JAGE_CHECK(i::games_category("public.app-category.games") && i::games_category("public.app-category.action-games") && !i::games_category("public.app-category.gamesx") && !i::games_category("games"));
}

// Bug: without player.ios.bundle_id every game's iOS build carried the engine maker's name in its identifier
JAGE_TEST(ios, the_bundle_identifier) {
    b::AppSettings app;
    std::string id, error;
    const auto identifier = [&](std::string_view player) {
        j::Value project;
        j::ParseError bad;
        id.clear();
        if (!j::parse("{\"player\": " + std::string(player) + "}", project, bad) || !b::read_app_settings(project, "TestGame", app, error)) return error;
        return i::bundle_id("", app, id, error) ? id : error;
    };
    struct Row { std::string_view player, mac, ios; };
    for (const Row& row : {Row{"{}", "com.testgame.testgame", "com.testgame.testgame"},
                           Row{R"({"product_name": "Tide Line 2!", "company_name": "Harbour & Sons"})", "com.harbour-sons.tide-line-2", "com.harbour-sons.tide-line-2"},
                           Row{R"({"product_name": "-_-"})", "com.game.game", "com.game.game"},
                           Row{R"({"application_identifiers": {"Standalone": "com.example.pilot"}})", "com.example.pilot", "com.example.pilot"},
                           Row{R"({"bundle_identifier": "com.example.river"})", "com.example.river", "com.example.river"},
                           Row{R"({"bundle_identifier": "com.example.river", "ios": {"bundle_id": "com.example.river-touch"}})", "com.example.river", "com.example.river-touch"}}) {
        const std::string got = identifier(row.player);
        std::printf("    %.*s: macOS %s, iOS %s\n", static_cast<int>(row.player.size()), row.player.data(), app.identifier.c_str(), got.c_str());
        JAGE_CHECK(app.identifier == row.mac && got == row.ios);
    }
    // a part that starts with a hyphen passes on macOS and not on iOS, whose tools would read it as an option
    JAGE_CHECK(has(identifier(R"({"bundle_identifier": "com.-tide.river"})"), "com.-tide.river") && app.identifier == "com.-tide.river" && has(error, "set player.ios.bundle_id"));
    app = {};
    app.ios_bundle_id = "com.example.tide";
    JAGE_CHECK(i::bundle_id("", app, id, error) && id == "com.example.tide");
    JAGE_CHECK(i::bundle_id("de.silentfuture.harbour", app, id, error) && id == "de.silentfuture.harbour");
    JAGE_CHECK(!i::bundle_id("harbour app", app, id, error) && has(error, "--bundle-id harbour app is no bundle identifier"));
    JAGE_CHECK(!i::valid_bundle_id("io.jage.engine") && !i::valid_bundle_id("IO.Jage.Engine") && !i::valid_bundle_id("io.jage.engine.sub") && !i::valid_bundle_id("io.jage.shell") && i::valid_bundle_id("io.jageworld.game") && i::valid_bundle_id("de.silentfuture.jage-test.game"));
    JAGE_CHECK(!i::bundle_id("io.jage.engine", app, id, error) && has(error, "reserved"));
    b::AppSettings reserved_app;
    reserved_app.ios_bundle_id = "io.jage.tool";
    JAGE_CHECK(!i::bundle_id("", reserved_app, id, error) && has(error, "reserved") && has(error, "player.ios.bundle_id"));
    JAGE_CHECK(i::bundle_id("com.example.jage", reserved_app, id, error) && id == "com.example.jage");
    // the project setting is read and checked with the others
    j::Value settings;
    j::ParseError perr;
    JAGE_CHECK(j::parse(R"({"player": {"ios": {"bundle_id": "io.jage.engine"}}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "reserved"));
    JAGE_CHECK(j::parse(R"({"player": {"ios": {"bundle_id": "de.silentfuture.harbour"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.ios_bundle_id == "de.silentfuture.harbour");
    JAGE_CHECK(j::parse(R"({"player": {"ios": {"bundle_id": "harbour"}}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.ios.bundle_id harbour is no bundle identifier"));
    JAGE_CHECK(j::parse(R"({"player": {"ios": "harbour"}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.ios is not an object"));
    j::Value edited(j::Object{});
    JAGE_CHECK(b::set_app_setting(edited, "ios.bundle_id", j::Value("de.silentfuture.harbour"), error) && edited.find("player")->find("ios")->find("bundle_id")->as_string() == "de.silentfuture.harbour");
    JAGE_CHECK(b::set_app_setting(edited, "ios.bundle_id", j::Value(), error) && edited.find("player")->find("ios") == nullptr);
}

// Bug: a portrait-only game wrote UIRequiresFullScreen alone, which the iOS 27 SDK ignores, so its scene stayed landscape on iPadOS 27.
JAGE_TEST(ios, a_portrait_only_game_keeps_the_full_screen_key_only_with_the_version_from_which_it_is_ignored) {
    i::Bundle bundle = sample(i::Variant::Device);
    bundle.orientations = {"portrait", "portrait-upside-down"};
    const std::string plist = i::info_plist(bundle);
    JAGE_CHECK(has(plist, "<key>UISupportedInterfaceOrientations~ipad</key>\n\t<array>\n\t\t<string>UIInterfaceOrientationPortrait</string>\n\t\t<string>UIInterfaceOrientationPortraitUpsideDown</string>\n\t</array>"));
    JAGE_CHECK(has(plist, "<key>UIRequiresFullScreen</key>\n\t<true/>\n\t<key>UIRequiresFullScreenIgnoredStartingWithVersion</key>\n\t<string>28</string>"));
    bundle.orientations = {"landscape-right", "portrait-upside-down", "portrait", "landscape-left"};
    JAGE_CHECK(!has(i::info_plist(bundle), "UIRequiresFullScreenIgnoredStartingWithVersion"));
}

// player.orientations: the default both landscapes, any set of the four, each once; a wrong value fails naming it.
JAGE_TEST(ios, the_orientations) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    JAGE_CHECK(j::parse(R"({"player": {"orientations": ["portrait", "landscape-right"]}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.orientations.size() == 2);
    i::Bundle bundle = sample(i::Variant::Device);
    bundle.orientations = app.orientations;
    const std::string plist = i::info_plist(bundle);
    JAGE_CHECK(has(plist, "<string>UIInterfaceOrientationPortrait</string>\n\t\t<string>UIInterfaceOrientationLandscapeRight</string>\n\t</array>") && !has(plist, "LandscapeLeft") && has(plist, "UIRequiresFullScreen"));
    bundle.orientations = {"landscape-right", "portrait-upside-down", "portrait", "landscape-left"};
    JAGE_CHECK(!has(i::info_plist(bundle), "UIRequiresFullScreen"));
    JAGE_CHECK(j::parse(R"({"player": {"orientations": ["landscape", "portrait"]}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.orientations names landscape, which is none of portrait, portrait-upside-down, landscape-left, landscape-right"));
    JAGE_CHECK(j::parse(R"({"player": {"orientations": ["portrait", "portrait"]}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "names portrait twice"));
    JAGE_CHECK(j::parse(R"({"player": {"orientations": []}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.orientations is empty"));
    JAGE_CHECK(j::parse(R"({"player": {"orientations": "portrait"}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "is not a list"));
    j::Value edited(j::Object{});
    JAGE_CHECK(b::set_app_setting(edited, "orientations", j::Value(j::Array{j::Value("portrait")}), error) && edited.find("player")->find("orientations")->as_array().size() == 1);
    JAGE_CHECK(!b::set_app_setting(edited, "orientations", j::Value("portrait"), error) && has(error, "takes a list of orientations"));
    JAGE_CHECK(!b::set_app_setting(edited, "orientations", j::Value(j::Array{j::Value("sideways")}), error) && has(error, "names sideways"));
}

// player.usage.photo_library: the text iOS shows before the gallery's add-only access, NSPhotoLibraryAddUsageDescription; absent without it.
JAGE_TEST(ios, the_photo_library_usage_text) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    i::Bundle bundle = sample(i::Variant::Device);
    JAGE_CHECK(!has(i::info_plist(bundle), "NSPhotoLibraryAddUsageDescription"));
    JAGE_CHECK(j::parse(R"({"player": {"share": true, "usage": {"photo_library": "Saves your picture"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.share);
    bundle.app.usage = app.usage;
    JAGE_CHECK(has(i::info_plist(bundle), "\t<key>NSPhotoLibraryAddUsageDescription</key>\n\t<string>Saves your picture</string>\n"));
    JAGE_CHECK(j::parse(R"({"player": {"usage": {"photos": "x"}}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) &&
               has(error, "camera, local_network, microphone, photo_library and photo_album"));
}

// player.usage.photo_album: the text iOS shows before the read-write access an album needs, NSPhotoLibraryUsageDescription; absent without it.
JAGE_TEST(ios, the_photo_album_usage_text) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    i::Bundle bundle = sample(i::Variant::Device);
    JAGE_CHECK(j::parse(R"({"player": {"share": true, "usage": {"photo_library": "Saves your picture"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    bundle.app.usage = app.usage;
    JAGE_CHECK(!has(i::info_plist(bundle), "NSPhotoLibraryUsageDescription"));
    JAGE_CHECK(b::set_app_setting(settings, "usage.photo_album", j::Value("Keeps your pictures in their own album"), error) && b::read_app_settings(settings, "Harbour", app, error));
    bundle.app.usage = app.usage;
    const std::string plist = i::info_plist(bundle);
    JAGE_CHECK(has(plist, "\t<key>NSPhotoLibraryUsageDescription</key>\n\t<string>Keeps your pictures in their own album</string>\n") &&
               has(plist, "\t<key>NSPhotoLibraryAddUsageDescription</key>\n\t<string>Saves your picture</string>\n"));
}

// player.haptics: the bundle's Info.plist carries JageHaptics, without which the device haptics backend drives nothing; absent by default.
JAGE_TEST(ios, the_haptics_switch) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    i::Bundle bundle = sample(i::Variant::Device);
    JAGE_CHECK(!has(i::info_plist(bundle), "JageHaptics"));
    JAGE_CHECK(j::parse(R"({"player": {"haptics": true}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.haptics);
    bundle.app.haptics = app.haptics;
    JAGE_CHECK(has(i::info_plist(bundle), "\t<key>JageHaptics</key>\n\t<true/>\n"));
}

// player.drawable_scale: 1 by default, a number from 0.25 to 1, refused outside with a text that names the range; app.set takes a number.
JAGE_TEST(ios, the_drawable_scale_setting) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    JAGE_CHECK(j::parse(R"({"player": {}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.drawable_scale == 1.0f);
    JAGE_CHECK(b::app_settings_json(app).find("drawable_scale")->as_double() == 1.0);
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 0.6}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.drawable_scale == 0.6f);
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 1}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.drawable_scale == 1.0f);
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 0.25}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error) && app.drawable_scale == 0.25f);
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 0.2}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) &&
               has(error, "player.drawable_scale is 0.2: it takes a share of the display's pixels per point from 0.25 to 1"));
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 2}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.drawable_scale is 2:"));
    // the number as written is checked, before it becomes a float that would round into the range
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 0.2499999999}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.drawable_scale is 0.2499999999:"));
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": 1.00000000001}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.drawable_scale is 1.00000000001:"));
    JAGE_CHECK(j::parse(R"({"player": {"drawable_scale": "0.5"}})", settings, perr) && !b::read_app_settings(settings, "Harbour", app, error) && has(error, "player.drawable_scale is not a number"));
    j::Value edited(j::Object{});
    JAGE_CHECK(b::set_app_setting(edited, "drawable_scale", j::Value(0.5), error) && edited.find("player")->find("drawable_scale")->as_double() == 0.5);
    JAGE_CHECK(!b::set_app_setting(edited, "drawable_scale", j::Value(0.1), error) && has(error, "from 0.25 to 1") && edited.find("player")->find("drawable_scale")->as_double() == 0.5);
    JAGE_CHECK(!b::set_app_setting(edited, "drawable_scale", j::Value("0.5"), error) && has(error, "takes a number from 0.25 to 1"));
    JAGE_CHECK(b::set_app_setting(edited, "drawable_scale", j::Value(), error) && edited.find("player")->find("drawable_scale") == nullptr);
}

// The profile's fields, its application identifier against the bundle's, its team and its date.
JAGE_TEST(ios, the_provisioning_profile) {
    i::Profile profile;
    std::string error;
    JAGE_CHECK(i::read_profile(profile_text("AB12CD34EF.de.silentfuture.tideline", "2027-11-18T10:00:00Z"), profile, error));
    JAGE_CHECK(profile.name == "Tide Line Development" && profile.team == "AB12CD34EF" && profile.application_identifier == "AB12CD34EF.de.silentfuture.tideline" && profile.devices.size() == 1 && !profile.all_devices);
    JAGE_CHECK(profile.entitlements.find("get-task-allow")->as_bool() && has(i::plist_text(profile.entitlements), "<key>keychain-access-groups</key>"));
    const std::string now = "2026-11-18T23:00:00Z";
    JAGE_CHECK(i::check_profile(profile, "de.silentfuture.tideline", "", now, error) && i::check_profile(profile, "de.silentfuture.tideline", "AB12CD34EF", now, error));
    JAGE_CHECK(!i::check_profile(profile, "de.silentfuture.testgame", "", now, error) && has(error, "signs the application identifier AB12CD34EF.de.silentfuture.tideline, which is not the bundle identifier de.silentfuture.testgame"));
    JAGE_CHECK(!i::check_profile(profile, "de.silentfuture.tideline", "ZZ99", now, error) && has(error, "is of the team AB12CD34EF, not of --team ZZ99"));
    JAGE_CHECK(!i::check_profile(profile, "de.silentfuture.tideline", "", "2027-11-18T10:00:01Z", error) && has(error, "expired on 2027-11-18T10:00:00Z"));
    // a wildcard profile signs every identifier below its prefix
    JAGE_CHECK(i::read_profile(profile_text("AB12CD34EF.de.silentfuture.*", "2027-11-18T10:00:00Z"), profile, error) && i::check_profile(profile, "de.silentfuture.testgame", "", now, error));
    JAGE_CHECK(!i::check_profile(profile, "com.example.game", "", now, error));
    JAGE_CHECK(!i::read_profile("<plist version=\"1.0\"><dict><key>Name</key><string>x</string></dict></plist>", profile, error) && has(error, "names no TeamIdentifier"));
    JAGE_CHECK(!i::read_profile("<plist version=\"1.0\"><dict><key>Name</key><string>x</string><key>TeamIdentifier</key><array><string>T</string></array></dict></plist>", profile, error) && has(error, "names no ApplicationIdentifierPrefix"));
    JAGE_CHECK(!i::read_profile("not a plist", profile, error) && has(error, "is no property list"));
    // an older account's prefix is not its team id: the identifier goes with the prefix, --team with the team
    JAGE_CHECK(i::read_profile(profile_text("9Z8Y7X6W5V.de.silentfuture.tideline", "2027-11-18T10:00:00Z", "9Z8Y7X6W5V"), profile, error) && profile.prefix == "9Z8Y7X6W5V" && profile.team == "AB12CD34EF");
    JAGE_CHECK(i::check_profile(profile, "de.silentfuture.tideline", "AB12CD34EF", now, error));
    JAGE_CHECK(!i::read_profile(profile_text("AB12CD34EF.de.silentfuture.tideline", "2027-11-18T10:00:00Z", "9Z8Y7X6W5V"), profile, error) || !i::check_profile(profile, "de.silentfuture.tideline", "", now, error));
    JAGE_CHECK(has(error, "with the prefix 9Z8Y7X6W5V"));
}

// The entitlements the signature carries: a wildcard profile's made concrete for the bundle, an explicit one's as they are; the rest kept.
JAGE_TEST(ios, the_entitlements_of_the_signature) {
    i::Profile profile;
    std::string error;
    JAGE_CHECK(i::read_profile(profile_text("AB12CD34EF.*", "2027-11-18T10:00:00Z"), profile, error));
    j::Value e = i::bundle_entitlements(profile, "de.silentfuture.testgame");
    JAGE_CHECK(e.find("application-identifier")->as_string() == "AB12CD34EF.de.silentfuture.testgame" && e.find("get-task-allow")->as_bool() && e.find("com.apple.developer.team-identifier")->as_string() == "AB12CD34EF");
    const j::Array& groups = e.find("keychain-access-groups")->as_array();
    JAGE_CHECK(groups.size() == 2 && groups[0].as_string() == "AB12CD34EF.de.silentfuture.testgame" && groups[1].as_string() == "AB12CD34EF.de.silentfuture.shared");
    JAGE_CHECK(!has(i::plist_text(e), "*"));
    JAGE_CHECK(i::read_profile(profile_text("AB12CD34EF.de.silentfuture.testgame", "2027-11-18T10:00:00Z"), profile, error));
    e = i::bundle_entitlements(profile, "de.silentfuture.testgame");
    JAGE_CHECK(e.find("application-identifier")->as_string() == "AB12CD34EF.de.silentfuture.testgame" && e.find("keychain-access-groups")->as_array()[0].as_string() == "AB12CD34EF.de.silentfuture.testgame");
    // the certificate and the device the profile names
    JAGE_CHECK(profile.certificates.size() == 1 && profile.certificates[0] == kCertificate && i::check_profile_identity(profile, kCertificate, "Apple Development: Alex Example", error));
    JAGE_CHECK(!i::check_profile_identity(profile, "1111111111111111111111111111111111111111", "Apple Development: Alex Example", error) && has(error, "is not among the 1 certificates of the provisioning profile"));
    JAGE_CHECK(i::check_profile_device(profile, "00008112-001A2B3C4D5E6F70", error));
    JAGE_CHECK(!i::check_profile_device(profile, "00008112-0000000000000000", error) && has(error, "does not provision the device 00008112-0000000000000000"));
}

// A development profile (get-task-allow true) signs with an Apple Development identity and never a --release build; a distribution profile is no development one.
JAGE_TEST(ios, a_development_profile_signs_with_a_development_identity_and_never_a_release_build) {
    i::Profile profile;
    std::string error;
    JAGE_CHECK(i::read_profile(profile_text("AB12CD34EF.de.silentfuture.testgame", "2027-11-18T10:00:00Z"), profile, error) && i::grants_task_allow(profile));
    JAGE_CHECK(i::check_profile_entitlements(profile, "Apple Development: Alex (ZZZZZZZZZZ)", false, error));
    JAGE_CHECK(!i::check_profile_entitlements(profile, "Apple Development: Alex (ZZZZZZZZZZ)", true, error) &&
               error == "the provisioning profile \"Tide Line Development\" is a development profile (it grants get-task-allow): a --release build is signed for distribution, "
                        "take an App Store or ad hoc distribution profile (manual 28, \"Platform signatures\")");
    JAGE_CHECK(!i::check_profile_entitlements(profile, "Apple Distribution: Alex (ZZZZZZZZZZ)", false, error) && has(error, "which signs with an Apple Development identity"));
    profile.entitlements = j::Value(j::Object{{"application-identifier", j::Value("AB12CD34EF.de.silentfuture.testgame")}, {"get-task-allow", j::Value(false)}});
    JAGE_CHECK(!i::grants_task_allow(profile) && i::check_profile_entitlements(profile, "Apple Distribution: Alex (ZZZZZZZZZZ)", true, error));
}

// A relative --out: the seal names each nested library relative to the bundle, so it is found and signed (Catalyst's libraries lie beside Contents/Resources).
JAGE_TEST(ios, the_seal_of_a_relative_out_folder_signs_its_nested_libraries) {
    if (!macos_part("the seal of a relative out folder, signed by codesign")) return;
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const jage::test::TempDir tmp("ios-relative-out");
    // the temporary folder spelled relative to the working directory
    const std::string cwd = p::normalize(p::current_directory());
    std::string out;
    for (std::ptrdiff_t k = std::count(cwd.begin(), cwd.end(), '/'); k > 0; --k) out += "../";
    out += tmp.path().substr(1);
    b::BuildOptions bo;
    bo.platform = "ios";
    bo.exporter_options = {{"catalyst", "on"}};
    const std::unique_ptr<b::ExportJob> job = exporter->start(b::ExportInput{&bo, tmp.path(), out, ""});
    b::AppSettings app;
    app.name = "Probe";
    app.version = "1.0";
    app.identifier = "de.silentfuture.probe";
    std::string error;
    JAGE_CHECK(job->check_options(error) && job->open(j::Value(j::Object{}), app, error));
    const std::string bundle = p::join(tmp.path(), "Probe.app"), library = p::join(bundle, "Contents/Frameworks/libprobe.dylib");
    std::vector<std::uint8_t> macho;
    JAGE_CHECK(p::read_file("/usr/bin/true", macho) && p::create_directories(p::join(bundle, "Contents/MacOS")) && p::create_directories(p::join(bundle, "Contents/Frameworks")) &&
               p::create_directories(p::join(bundle, "Contents/Resources")));
    JAGE_CHECK(p::write_file(p::join(bundle, "Contents/MacOS/Probe"), macho) && p::set_executable(p::join(bundle, "Contents/MacOS/Probe")) && p::write_file(library, macho));
    JAGE_CHECK(p::write_text(p::join(bundle, "Contents/Info.plist"), "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>Probe</string>"
                                                                      "<key>CFBundleIdentifier</key><string>de.silentfuture.probe</string></dict></plist>\n"));
    b::LayoutFile lib;
    lib.path = "../Frameworks/libprobe.dylib";
    lib.cls = "code";
    lib.code_signed = true;
    b::BuildResult result;
    std::string stage;
    const bool sealed = job->prepare_seal(false, false, {lib}, result, error) && job->seal(false, false, result, stage, error);
    if (!sealed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(sealed && stage == "sign");
    const std::string_view display[] = {"--display", "--verbose=2", library};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", display, r) && r.exit_code == 0 && has(r.stdout_text + r.stderr_text, "Signature=adhoc"));
}

// The identity among this Mac's by name, part of it or hash; none listed names Xcode's settings.
JAGE_TEST(ios, the_signing_identity) {
    const std::string listing = "  1) 0A1B2C3D4E5F60718293A4B5C6D7E8F901234567 \"Apple Development: Alex Example (QX7R4K2M9P)\"\n"
                                "  2) 1111111111111111111111111111111111111111 \"Apple Development: Ida Example (ZZ11ZZ11ZZ)\"\n"
                                "  3) 2222222222222222222222222222222222222222 \"Apple Development: Ida Example (ZZ11ZZ11ZZ)\"\n     3 valid identities found\n";
    i::Identity found;
    std::string error;
    // codesign always gets the hash: the name resolved to it, or the hash given
    JAGE_CHECK(i::find_identity(listing, "Apple Development: Alex Example (QX7R4K2M9P)", found, error) && found.hash == "0A1B2C3D4E5F60718293A4B5C6D7E8F901234567");
    JAGE_CHECK(i::find_identity(listing, "2222222222222222222222222222222222222222", found, error) && found.hash == "2222222222222222222222222222222222222222" && found.name == "Apple Development: Ida Example (ZZ11ZZ11ZZ)");
    JAGE_CHECK(i::find_identity(listing, "Alex", found, error) && found.hash == "0A1B2C3D4E5F60718293A4B5C6D7E8F901234567");
    // a renewed certificate shares its name: the name is refused with both hashes
    JAGE_CHECK(!i::find_identity(listing, "Apple Development: Ida Example (ZZ11ZZ11ZZ)", found, error) && has(error, "names 2 code signing identities") && has(error, "1111111111111111111111111111111111111111") && has(error, "by its SHA-1"));
    JAGE_CHECK(!i::find_identity(listing, "Apple Development", found, error) && has(error, "names 3 code signing identities"));
    JAGE_CHECK(!i::find_identity("     0 valid identities found\n", "Apple Development: Alex Example", found, error) && has(error, "lists none") && has(error, "Xcode > Settings > Accounts"));
}

// What a build refuses before it writes: the two variants at once, options the variant has no use for, a device's half signature.
JAGE_TEST(ios, the_refusals) {
    const jage::test::TempDir proj_dir("ios-refusals-project", false), out_dir("ios-refusals-out", false);
    b::BuildOptions o;
    o.project = proj_dir.path();
    o.out = out_dir.path();
    o.platform = "ios";
    b::BuildResult r;
    std::string error;
    const auto refused = [&](std::vector<std::pair<std::string, std::string>> options, std::vector<std::string> run, std::string_view why) {
        o.exporter_options = std::move(options);
        o.run_arguments = std::move(run);
        return !b::build_project(o, r, error) && has(error, why);
    };
    JAGE_CHECK(refused({{"simulator", "on"}, {"catalyst", "on"}}, {}, "--simulator and --catalyst exclude each other"));
    JAGE_CHECK(refused({{"keystore", "k.jks"}}, {}, "build an Android client"));
    // the signature's refusals come before any file is written
    i::Profile profile;
    i::Identity name;
    JAGE_CHECK(!i::detail::check_signing(i::Variant::Simulator, {"Apple Development: X", "", ""}, "de.silentfuture.testgame", false, name, profile, error) && has(error, "a simulator bundle is signed ad hoc"));
    JAGE_CHECK(!i::detail::check_signing(i::Variant::Device, {"Apple Development: X", "", ""}, "de.silentfuture.testgame", false, name, profile, error) && has(error, "takes both --identity <name> and --provisioning-profile <file>"));
    JAGE_CHECK(!i::detail::check_signing(i::Variant::Device, {"Apple Development: X", "/no/such.mobileprovision", ""}, "de.silentfuture.testgame", false, name, profile, error) && has(error, "does not exist"));
    JAGE_CHECK(i::detail::check_signing(i::Variant::Device, {}, "de.silentfuture.testgame", false, name, profile, error) && name.hash.empty());
    // another host is refused with the reason; Xcode's tools are the rest's
    if (b::host_platform() != "macos") JAGE_CHECK(refused({}, {}, "build it on a Mac with Xcode"));
    if (!macos_part("the refusals of --install, --device, --launch-timeout and the run arguments, and the profile decoded by security cms")) return;
    JAGE_CHECK(refused({{"catalyst", "on"}, {"install", "on"}}, {}, "takes neither --install nor --device"));
    JAGE_CHECK(refused({{"device", "iPad"}}, {}, "--device names where --install and --launch go"));
    JAGE_CHECK(refused({{"launch", "on"}, {"launch-timeout", "0"}}, {}, "--launch-timeout takes seconds"));
    JAGE_CHECK(refused({}, {"--frames", "10"}, "the arguments after -- go to the app --launch starts"));
    // a file that is no signed profile does not decode
    const jage::test::TempDir fake_tmp_1("ios-fake.mobileprovision", false);
    const std::string& fake = fake_tmp_1.path();
    JAGE_CHECK(p::write_text(fake, profile_text("AB12CD34EF.de.silentfuture.testgame", "2027-11-18T10:00:00Z")));
    JAGE_CHECK(!i::detail::check_signing(i::Variant::Device, {"Apple Development: X", fake, ""}, "de.silentfuture.testgame", false, name, profile, error) && has(error, "does not decode the provisioning profile"));
    (void)p::remove_file(fake);
}

// The console's exit line, a Mach-O's build version, a Metal library's target, and the bundle's form of the manifest's code steps.
JAGE_TEST(ios, the_exit_line_the_images_and_the_layout_form) {
    int code = 0;
    const std::string nonce = "0f1e2d3c4b5a69788796a5b4c3d2e1f0";
    JAGE_CHECK(i::exit_line_text(3, nonce) == "platform: jage_ios_main returned 3 (launch " + nonce + ")");
    JAGE_CHECK(i::exit_line("played 0 frames\n" + i::exit_line_text(3, nonce) + "\n", nonce, code) && code == 3);
    JAGE_CHECK(i::exit_line(i::exit_line_text(0, nonce) + "\r\n" + i::exit_line_text(12, nonce), nonce, code) && code == 12);
    // a game's line or an echoed argument does not end the run: inside a line, without this launch's nonce, or with another one
    code = -7;
    JAGE_CHECK(!i::exit_line("game: say platform: jage_ios_main returned 0 (launch " + nonce + ")\n", nonce, code));
    JAGE_CHECK(!i::exit_line("platform: jage_ios_main returned 0\n", nonce, code) && !i::exit_line(i::exit_line_text(0, "ffff") + "\n", nonce, code));
    JAGE_CHECK(!i::exit_line(i::exit_line_text(0, nonce) + " and more\n", nonce, code) && !i::exit_line(i::exit_line_text(0, nonce), "", code) && code == -7);
    std::uint32_t os = 0, platform = 0;
    const std::uint8_t header[16] = {'M', 'T', 'L', 'B', 1, 0, 2, 0, 8, 0, 0, 0x82, 18, 0, 0, 0};
    JAGE_CHECK(i::metal_library_target(header, platform, os) && platform == 2 && os == 18 && !i::metal_library_target(std::span<const std::uint8_t>(header, 8), platform, os));
    JAGE_CHECK(i::variant_platform(i::Variant::Device) == 2 && i::variant_platform(i::Variant::Simulator) == 7 && i::variant_platform(i::Variant::Catalyst) == 6 && i::variant_sdk(i::Variant::Catalyst) == "maccatalyst");
    // a Catalyst layout's code steps to Contents/Frameworks; a flat bundle's lies inside it
    JAGE_CHECK(b::detail::inside_build("../Frameworks/libgame.dylib"));
    JAGE_CHECK(!b::detail::parent_step_allowed("/x/build", "../Frameworks/libgame.dylib") && b::detail::inside_build("Frameworks/libgame.dylib"));
    if (!macos_part("the build version of this test executable, a Mach-O file")) return;
    std::vector<std::uint8_t> self;
    std::string minimum;
    JAGE_CHECK(p::read_file(p::executable_path(), self) && i::macho_build_version(self, platform, minimum) && platform == 1 && !minimum.empty());
}

// The iOS form answers for iOS bundles only: an APK's and a macOS bundle's lookups are what they were without it.
JAGE_TEST(ios, the_layout_form_is_ios_only) {
    const p::PackageRoots before = p::package_roots();
    // an installed iOS app's code lies in its Frameworks (no archive)
    p::set_package_roots({"/apps/Game.app", "/apps/Game.app/Frameworks", {}});
    JAGE_CHECK(b::listed_file_path("/apps/Game.app", "Frameworks/libgame.dylib") == "/apps/Game.app/Frameworks/libgame.dylib" && b::player_layout_directory("/elsewhere") == "/apps/Game.app");
    p::set_package_roots({"/apps/Game.app/Contents/Resources", "/apps/Game.app/Contents/Frameworks", {}});
    JAGE_CHECK(b::listed_file_path("/apps/Game.app/Contents/Resources", "../Frameworks/libgame.dylib") == "/apps/Game.app/Contents/Frameworks/libgame.dylib");
    // an APK's package: a listed file below a top-level Frameworks folder stays in its assets
    p::set_package_roots({"/android_asset", "/android_lib", "/data/app/base.apk"});
    JAGE_CHECK(b::listed_file_path("/android_asset", "Frameworks/readme.txt") == "/android_asset/Frameworks/readme.txt");
    JAGE_CHECK(b::listed_file_path("/android_asset", "../lib/arm64-v8a/libgame.so") == "/android_lib/libgame.so");
    p::set_package_roots(before);
    // a macOS bundle's manifest takes no step to Contents/Frameworks; a Catalyst bundle's, whose Info.plist names UIDeviceFamily, does
    const jage::test::TempDir dir_tmp_2("ios-forms", false);
    const std::string& dir = dir_tmp_2.path();
    const std::string mac = p::join(dir, "Mac.app"), catalyst = p::join(dir, "Cat.app");
    i::Bundle bundle = sample(i::Variant::Catalyst);
    JAGE_CHECK(p::create_directories(p::join(mac, "Contents/Resources")) && p::create_directories(p::join(catalyst, "Contents/Resources")));
    JAGE_CHECK(p::write_text(p::join(mac, "Contents/Info.plist"), b::info_plist(b::AppSettings{}, "Mac", 0, "0123456789ab", "15.0")) && p::write_text(p::join(catalyst, "Contents/Info.plist"), i::info_plist(bundle)));
    JAGE_CHECK(!b::detail::parent_step_allowed(p::join(mac, "Contents/Resources"), "../Frameworks/libgame.dylib") && b::detail::parent_step_allowed(p::join(mac, "Contents/Resources"), "../MacOS/Mac"));
    JAGE_CHECK(b::detail::parent_step_allowed(p::join(catalyst, "Contents/Resources"), "../Frameworks/libgame.dylib"));
    // a folder of several flat bundles: the first by name
    JAGE_CHECK(p::create_directories(p::join(dir, "B.app")) && p::write_text(p::join(dir, "B.app/manifest.json"), "{}") && p::create_directories(p::join(dir, "A.app")) && p::write_text(p::join(dir, "A.app/manifest.json"), "{}"));
    JAGE_CHECK(b::layout_directory(dir) == p::join(dir, "A.app"));
    (void)p::remove_directory(dir);
}

// The calls of --install and --launch, argument by argument; the simulators their list gives and the one the step takes (devices: build.ios_module).
JAGE_TEST(ios, the_calls_of_install_and_launch) {
    const std::vector<std::string> game{"--json-output", "/tmp/x", "--", "-e"};
    JAGE_CHECK((i::detail::devicectl_launch_args("iPad", "de.silentfuture.testgame", game) ==
                std::vector<std::string>{"devicectl", "device", "process", "launch", "--console", "--terminate-existing", "--device=iPad", "--", "de.silentfuture.testgame", "--json-output", "/tmp/x", "--", "-e"}));
    JAGE_CHECK((i::detail::devicectl_install_args("-weird name", "-out/Game.app") == std::vector<std::string>{"devicectl", "device", "install", "app", "--device=-weird name", "--", "./-out/Game.app"}));
    JAGE_CHECK((i::detail::simctl_install_args("UDID", "-out/Game.app") == std::vector<std::string>{"simctl", "install", "UDID", "./-out/Game.app"}));
    JAGE_CHECK((i::detail::simctl_launch_args("UDID", "de.silentfuture.testgame", game) ==
                std::vector<std::string>{"simctl", "launch", "--console-pty", "--terminate-running-process", "UDID", "de.silentfuture.testgame", "--json-output", "/tmp/x", "--", "-e"}));
    JAGE_CHECK((i::detail::launch_environment(i::Variant::Simulator, "ab") == std::vector<std::string>{"SIMCTL_CHILD_JAGE_LAUNCH_NONCE=ab"}));
    JAGE_CHECK((i::detail::launch_environment(i::Variant::Device, "ab") == std::vector<std::string>{"DEVICECTL_CHILD_JAGE_LAUNCH_NONCE=ab"}));
    JAGE_CHECK((i::detail::launch_environment(i::Variant::Catalyst, "ab") == std::vector<std::string>{"JAGE_LAUNCH_NONCE=ab"}));
    // a bundle id or option value that starts with a dash is no bundle id
    JAGE_CHECK(!i::valid_bundle_id("-de.silentfuture.game") && !i::valid_bundle_id("de.-x") && i::valid_bundle_id("de.silent-future.game"));
    std::vector<i::detail::SimDevice> sims;
    JAGE_CHECK(i::detail::parse_simulators(R"j({"devices": {"com.apple.CoreSimulator.SimRuntime.iOS-17-5": [{"udid": "OLD", "name": "iPad Old", "state": "Booted", "deviceTypeIdentifier": "com.apple.CoreSimulator.SimDeviceType.iPad-Air"}],
        "com.apple.CoreSimulator.SimRuntime.iOS-27-2": [{"udid": "PHONE", "name": "iPhone 18", "state": "Shutdown", "deviceTypeIdentifier": "com.apple.CoreSimulator.SimDeviceType.iPhone-18"},
                                                       {"udid": "PAD", "name": "iPad Air", "state": "Shutdown", "deviceTypeIdentifier": "com.apple.CoreSimulator.SimDeviceType.iPad-Air-11"}],
        "com.apple.CoreSimulator.SimRuntime.watchOS-12-0": [{"udid": "WATCH", "name": "Watch", "state": "Booted", "deviceTypeIdentifier": "watch"}]}})j", sims) && sims.size() == 3);
    JAGE_CHECK(i::detail::runtime_meets_minimum("com.apple.CoreSimulator.SimRuntime.iOS-18-0") && !i::detail::runtime_meets_minimum("com.apple.CoreSimulator.SimRuntime.iOS-17-5"));
    i::detail::SimDevice sim;
    std::string error;
    // the booted one of an old runtime is passed over for the first iPad of iOS 18 or newer
    JAGE_CHECK(i::detail::choose_simulator(sims, "", sim, error) && sim.udid == "PAD");
    JAGE_CHECK(!i::detail::choose_simulator(sims, "iPad Old", sim, error) && has(error, "older than the bundle's MinimumOSVersion 18.0"));
    JAGE_CHECK(i::detail::choose_simulator(sims, "PHONE", sim, error) && sim.name == "iPhone 18" && !i::detail::choose_simulator(sims, "nothing", sim, error));
}

// Every iOS variant (device, simulator, Catalyst) refuses a player.version that CFBundleShortVersionString cannot carry.
JAGE_TEST(ios, invalid_player_version_is_refused_for_every_ios_variant) {
    std::string error;
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const j::Value empty(j::Object{});
    const std::vector<std::pair<std::string, std::string>> variants[] = {{}, {{"simulator", "on"}}, {{"catalyst", "on"}}};
    for (const auto& opts : variants) {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.project = "Game";
        bo.exporter_options = opts;
        b::ExportInput in;
        in.options = &bo;
        in.project = "Game";
        for (const char* bad : {"1.0-beta", "2.3.4.5", "v1.0"}) {
            b::AppSettings app;
            app.name = "Game";
            app.version = bad;
            app.category = "public.app-category.games";
            app.identifier = "de.silentfuture.game";
            const std::unique_ptr<b::ExportJob> job = exporter->start(in);
            if (b::host_platform() == "macos") JAGE_CHECK(job->check_options(error));
            JAGE_CHECK(!job->open(empty, app, error) && has(error, "player.version") && has(error, "one to three non-negative integers"));
        }
        b::AppSettings good;
        good.name = "Game";
        good.version = "1.2.3";
        good.category = "public.app-category.games";
        good.identifier = "de.silentfuture.game";
        const std::unique_ptr<b::ExportJob> job = exporter->start(in);
        if (b::host_platform() == "macos") JAGE_CHECK(job->check_options(error));
        JAGE_CHECK(job->open(empty, good, error));
    }
}

// A C# game's NativeAOT library: each variant's RID and SDK, its place in Frameworks, and code of another platform refused.
JAGE_TEST(ios, the_csharp_target_of_each_variant) {
    std::string error;
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const b::NativeGame game;
    struct Case {
        std::vector<std::pair<std::string, std::string>> options;
        const char* rid;
        const char* sysroot;
        const char* file;
    };
    const Case cases[] = {{{}, "ios-arm64", "iPhoneOS", "Frameworks/JageGame.dylib"},
                          {{{"simulator", "on"}}, "iossimulator-arm64", "iPhoneSimulator", "Frameworks/JageGame.dylib"},
                          {{{"catalyst", "on"}}, "maccatalyst-arm64", "MacOSX", "../Frameworks/JageGame.dylib"}};
    // another platform's RID is refused before Xcode is asked, and each variant's library has its place
    {
        b::NativeTarget t;
        JAGE_CHECK(!exporter->native_target(game, j::Value(j::Object{{"rid", j::Value("osx-arm64")}}), t, error) && has(error, "none of ios-arm64, iossimulator-arm64 and maccatalyst-arm64"));
    }
    for (const Case& c : cases) {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.exporter_options = c.options;
        JAGE_CHECK(exporter->start(b::ExportInput{&bo, "Game", "", ""})->native_game_file() == c.file);
    }
    if (!macos_part("each variant's SDK from xcrun, and this Mach-O test executable refused as the game")) return;
    for (const Case& c : cases) {
        b::NativeTarget t;
        JAGE_CHECK(exporter->native_target(game, j::Value(j::Object{{"rid", j::Value(c.rid)}}), t, error));
        const auto property = [&](std::string_view prefix) {
            for (const std::string& x : t.properties) if (x.starts_with(prefix)) return x;
            return std::string();
        };
        JAGE_CHECK(property("AppleMinOSVersion=") == "AppleMinOSVersion=18.0");
        JAGE_CHECK(has(property("SysRoot="), c.sysroot) && !has(t.key, "/") && has(t.project, "<UseAppHost>false</UseAppHost>"));
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.exporter_options = c.options;
        const std::unique_ptr<b::ExportJob> job = exporter->start(b::ExportInput{&bo, "Game", "", ""});
        JAGE_CHECK(job->check_options(error) && job->native_game_file() == c.file);
        // this test executable is macOS code (platform 1): no variant's bundle takes it as the game
        b::LayoutFile mac{c.file, "code", p::executable_path(), {}, false};
        JAGE_CHECK(!job->add_native_game(mac, error) && has(error, "the game's NativeAOT library") && has(error, "is built for the Mach-O platform 1") && !mac.code_signed);
    }
}

// player.native_libraries of each variant's RID: Mach-O dylibs in Frameworks, a universal file by its arm64 slice, another platform's refused.
JAGE_TEST(ios, the_native_libraries_of_each_variant) {
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const auto put = [](std::vector<std::uint8_t>& v, std::size_t at, std::uint32_t x, bool big) {
        for (std::size_t i = 0; i < 4; ++i) v[at + i] = static_cast<std::uint8_t>(x >> (big ? 24 - 8 * i : 8 * i));
    };
    // a thin arm64 dylib with one LC_BUILD_VERSION of `platform`, minimum 18.0
    const auto thin = [&](std::uint32_t platform) {
        std::vector<std::uint8_t> v(64, 0);
        const std::pair<std::size_t, std::uint32_t> fields[] = {{0, 0xfeedfacfu}, {4, 0x0100000cu}, {12, 6u}, {16, 1u}, {20, 24u}, {32, 0x32u}, {36, 24u}};
        for (const auto& [at, x] : fields) put(v, at, x, false);
        put(v, 40, platform, false);
        put(v, 44, 18u << 16, false);
        return v;
    };
    const auto fat = [&](std::uint32_t platform) {
        const std::vector<std::uint8_t> slice = thin(platform);
        std::vector<std::uint8_t> v(4096 * 3, 0);
        const std::pair<std::size_t, std::uint32_t> fields[] = {{0, 0xcafebabeu}, {4, 2u}, {8, 0x01000007u}, {16, 4096u}, {20, 64u}, {28, 0x0100000cu}, {36, 8192u}, {40, 64u}};
        for (const auto& [at, x] : fields) put(v, at, x, true);
        std::copy(slice.begin(), slice.end(), v.begin() + 8192);
        return v;
    };
    std::uint32_t platform = 0;
    std::string minimum, error;
    JAGE_CHECK(i::macho_build_version(fat(7), platform, minimum) && platform == 7 && minimum == "18.0");
    JAGE_CHECK(b::is_apple_library_key("iossimulator-arm64") && b::is_native_library_key("maccatalyst-arm64") && !b::is_apple_library_key("linux-arm64"));
    JAGE_CHECK(b::check_desktop_library(thin(2), "libplugin.dylib", "ios-arm64", error) && b::check_desktop_library(fat(7), "libplugin.dylib", "iossimulator-arm64", error));
    JAGE_CHECK(!b::check_desktop_library(thin(6), "libplugin.so", "maccatalyst-arm64", error) && has(error, "is not named <name>.dylib"));
    const jage::test::TempDir dir_tmp("ios-native-libraries");
    const std::string device = p::join(dir_tmp.path(), "device.dylib"), simulator = p::join(dir_tmp.path(), "simulator.dylib");
    JAGE_CHECK(p::write_file(device, thin(2)) && p::write_file(simulator, fat(7)));
    struct Case {
        std::vector<std::pair<std::string, std::string>> options;
        const char* rid;
        const char* folder;
        const std::string* own;
        const char* line;
    };
    const Case cases[] = {{{}, "ios-arm64", "Frameworks", &device, "native library Frameworks/libplugin.dylib (ios-arm64, 64 bytes) in Frameworks/"},
                          {{{"simulator", "on"}}, "iossimulator-arm64", "Frameworks", &simulator, "native library Frameworks/libplugin.dylib (iossimulator-arm64, 64 bytes) in Frameworks/"},
                          {{{"catalyst", "on"}}, "maccatalyst-arm64", "../Frameworks", nullptr, "native library ../Frameworks/libplugin.dylib (maccatalyst-arm64, 64 bytes) in Contents/Frameworks/"}};
    for (const Case& c : cases) {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.exporter_options = c.options;
        const j::Value runtime(j::Object{{"aot", j::Value(j::Object{{"rid", j::Value(c.rid)}})}});
        const std::unique_ptr<b::ExportJob> job = exporter->start(b::ExportInput{&bo, "Game", "", "", &runtime});
        // Variant-derived keys and folders do not depend on check_options or a macOS host.
        JAGE_CHECK(job->native_library_key() == std::optional<std::string>(c.rid) && job->native_library_folder() == c.folder);
        const bool checked = job->check_options(error);
        if (b::host_platform() == "macos") JAGE_CHECK(checked);
        else JAGE_CHECK(!checked && has(error, "build it on a Mac with Xcode"));
        // the report line names the bundle folder the library went to, not the player's
        JAGE_CHECK(b::native_library_line(b::NativeLibraryReport{std::string(c.folder) + "/libplugin.dylib", c.rid, 64, job->native_library_place()}) == c.line);
        if (c.own != nullptr) {
            b::LayoutFile own{std::string(c.folder) + "/libplugin.dylib", "code", *c.own, {}, false};
            JAGE_CHECK(job->add_native_library(own, error) && own.code_signed);
        }
        // the device's library in no other variant's bundle
        b::LayoutFile other{std::string(c.folder) + "/libplugin.dylib", "code", c.own == &device ? simulator : device, {}, false};
        JAGE_CHECK(!job->add_native_library(other, error) && has(error, "player.native_libraries: ") && has(error, "is built for the Mach-O platform") && !other.code_signed);
    }
}

// Acceptance: a package's module of the variant's key goes to Frameworks/, its allowed ios.plist keys, a granted tier-2
// key and its ios.usage text reach Info.plist; every key outside the allowlist, an ungranted tier-2 key and a clashing or unknown use refuse.
JAGE_TEST(ios, a_packages_parts_reach_the_bundle) {
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const jage::test::TempDir temp("ios-package-parts");
    const std::string dir = temp.path(), project = p::join(dir, "game"), cam = p::join(dir, "cam");
    const auto write = [](const std::string& file, std::string_view text) { return p::create_directories(std::string(p::parent_path(file))) && p::write_text(file, text); };
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(project, "Card Game", error));
    JAGE_CHECK(write(p::join(cam, "ios/libcam.dylib"), "a module of ios-arm64") && write(p::join(cam, "assets/cam.txt"), "cam"));
    const auto descriptor = [&](std::string_view plist, std::string_view usage = R"({"camera":"Reads the marker on the card"})") {
        JAGE_CHECK(write(p::join(cam, "ios/info.json"), plist));
        return write(p::join(cam, "package.json"), R"({"name":"cam","version":"1.0.0","licence":"MIT","assets":"assets","modules":{"ios-arm64":["ios/libcam.dylib"]},)"
                                                   R"("ios":{"plist":"ios/info.json","usage":)" + std::string(usage) + "}}");
    };
    JAGE_CHECK(descriptor(R"({"UIStatusBarHidden": true, "UIBackgroundModes": ["audio"]})"));
    const std::vector<std::string_view> add = {"add", "../cam", "--project", project};
    JAGE_CHECK(b::package_command(add) == 0);
    // the project grants UIBackgroundModes in cam's row: a capability shows in the project
    const auto grant = [&](std::string_view grants) {
        std::string text;
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(p::join(project, "project.json"), text) && j::parse(text, doc, pe));
        for (j::Value& row : doc.find("dependencies")->as_array())
            if (row.find("name")->as_string() == "cam") {
                std::erase_if(row.as_object(), [](const auto& m) { return m.first == "ios_plist_grants"; });
                if (!grants.empty()) { j::Value g; JAGE_CHECK(j::parse(grants, g, pe)); row.as_object().emplace_back("ios_plist_grants", std::move(g)); }
            }
        return p::write_text(p::join(project, "project.json"), j::write(doc) + "\n");
    };
    JAGE_CHECK(grant(R"(["UIBackgroundModes"])"));
    const auto job_open = [&](std::unique_ptr<b::ExportJob>& job, b::BuildOptions& bo, std::string& why) {
        jage::scene::Project pr;
        b::AppSettings app;
        bo.platform = "ios";
        static const j::Value runtime(j::Object{{"platform", j::Value("ios")}});
        job = exporter->start(b::ExportInput{&bo, project, p::join(dir, "out"), p::join(dir, "runtime"), &runtime});
        return pr.open(project, why) && (b::host_platform() != "macos" || job->check_options(why)) && b::read_app_settings(pr.settings(), pr.name(), app, why) && job->open(pr.settings(), app, why);
    };
    b::BuildOptions bo;
    std::unique_ptr<b::ExportJob> job;
    const bool opened = job_open(job, bo, error);
    jage::test::check(opened, error.c_str());
    JAGE_CHECK(job->native_library_key() == std::optional<std::string>("ios-arm64") && job->module_folder() == "Frameworks" && job->native_library_folder() == "Frameworks");
    std::vector<jage::assets::GamePackage> closure;
    std::vector<b::PackageNativeFile> native;
    JAGE_CHECK(jage::assets::read_packages(project, closure, error) && b::package_native_files(closure, "ios-arm64", native, error));
    JAGE_CHECK(native.size() == 1 && native[0].module && native[0].file.ends_with("cam/ios/libcam.dylib"));
    std::string plist;
    b::BuildResult result;
    result.build_id = std::string(64, 'a');
    JAGE_CHECK(job->finish_layout(result, [&](const std::string& path, std::span<const std::uint8_t> bytes, bool) {
        if (path.ends_with("Info.plist")) plist.assign(bytes.begin(), bytes.end());
        return true;
    }, error));
    JAGE_CHECK(has(plist, "<key>NSCameraUsageDescription</key>\n\t<string>Reads the marker on the card</string>") && has(plist, "<key>UIStatusBarHidden</key>\n\t<true/>"));
    JAGE_CHECK(has(plist, "<key>UIBackgroundModes</key>\n\t<array>\n\t\t<string>audio</string>"));
    // the build names the package a camera usage text comes from, as a line and as a member of --json
    const auto camera_owner = [](const b::BuildResult& r) {
        for (const auto& [k, v] : r.report) if (k == "ios_camera_usage_package") return v.as_string();
        return std::string();
    };
    const std::string camera_line = "  camera usage text (NSCameraUsageDescription) from the package cam";
    JAGE_CHECK(camera_owner(result) == "cam" && std::ranges::find(result.report_lines, camera_line) != result.report_lines.end());
    // refusals, each when the job opens, before anything is written
    const auto refused = [&](std::string_view words) {
        b::BuildOptions o;
        std::unique_ptr<b::ExportJob> j2;
        std::string why;
        const bool ok = job_open(j2, o, why);
        if (ok || !has(why, words)) std::printf("    expected \"%s\": %s\n", std::string(words).c_str(), ok ? "opened" : why.c_str());
        return !ok && has(why, words);
    };
    JAGE_CHECK(grant({}));
    JAGE_CHECK(refused("package cam names the Info.plist key UIBackgroundModes, which the project grants by name: add \"ios_plist_grants\": [\"UIBackgroundModes\"] to the row of cam"));
    JAGE_CHECK(grant(R"(["UIBackgroundModes"])"));
    JAGE_CHECK(descriptor(R"({"UIBackgroundModes": ["voip"]})"));
    JAGE_CHECK(refused("with the background mode voip, which is none of"));
    JAGE_CHECK(descriptor(R"({"LSApplicationQueriesSchemes": ["tel"]})"));
    JAGE_CHECK(refused("package cam names the Info.plist key LSApplicationQueriesSchemes, which the project grants by name"));
    JAGE_CHECK(descriptor(R"({"UIFoo": true})"));
    JAGE_CHECK(refused("package cam names the Info.plist key UIFoo, which is no key a package may set"));
    JAGE_CHECK(descriptor(R"({"UIStatusBarHidden": "yes"})"));
    JAGE_CHECK(refused("package cam names the Info.plist key UIStatusBarHidden with a value that is no boolean"));
    JAGE_CHECK(descriptor(R"({"CFBundleIdentifier": "com.example.other"})"));
    JAGE_CHECK(refused("package cam names the Info.plist key CFBundleIdentifier, which the engine writes itself"));
    JAGE_CHECK(descriptor(R"({"JageHaptics": true})"));
    JAGE_CHECK(refused("package cam names the Info.plist key JageHaptics, and the prefix Jage is the engine's"));
    JAGE_CHECK(descriptor(R"({"UIRequiresFullScreen": true})"));
    JAGE_CHECK(refused("package cam names the Info.plist key UIRequiresFullScreen, which the engine writes itself"));
    JAGE_CHECK(descriptor(R"({"NSLocationWhenInUseUsageDescription": "x"})"));
    JAGE_CHECK(refused("package cam names the Info.plist key NSLocationWhenInUseUsageDescription, a usage text, which comes only through ios.usage or player.usage"));
    JAGE_CHECK(descriptor(R"({"UIStatusBarHidden": true})", R"({"gps":"Finds the card"})"));
    JAGE_CHECK(refused("package cam: ios.usage.gps is no use"));
    JAGE_CHECK(descriptor(R"({"UIStatusBarHidden": true})"));
    const std::string twin = p::join(dir, "twin");
    JAGE_CHECK(write(p::join(twin, "ios/info.json"), R"({"UIStatusBarHidden": false})") && write(p::join(twin, "assets/twin.txt"), "twin"));
    JAGE_CHECK(write(p::join(twin, "package.json"), R"({"name":"twin","version":"1.0.0","licence":"MIT","assets":"assets","ios":{"plist":"ios/info.json"}})"));
    const std::vector<std::string_view> add_twin = {"add", "../twin", "--project", project};
    JAGE_CHECK(b::package_command(add_twin) == 0);
    JAGE_CHECK(refused("packages cam and twin both name the Info.plist key UIStatusBarHidden"));
    const std::vector<std::string_view> remove_twin = {"remove", "twin", "--project", project};
    JAGE_CHECK(b::package_command(remove_twin) == 0);
    {
        jage::scene::Project pr;
        JAGE_CHECK(pr.open(project, error) && b::set_app_setting(pr.settings(), "usage.camera", j::Value("The game reads cards"), error) && pr.save(error));
        JAGE_CHECK(refused("package cam gives ios.usage.camera, which player.usage or another package gives as well"));
        JAGE_CHECK(b::set_app_setting(pr.settings(), "usage.camera", j::Value(), error) && pr.save(error));
        // player.ios_ar takes the package's camera text, and the build still names the package
        JAGE_CHECK(b::set_app_setting(pr.settings(), "ios_ar", j::Value("required"), error) && pr.save(error));
        b::BuildOptions o;
        std::unique_ptr<b::ExportJob> ar_job;
        b::BuildResult ar_result;
        ar_result.build_id = std::string(64, 'a');
        const bool ar_opened = job_open(ar_job, o, error);
        jage::test::check(ar_opened, error.c_str());
        JAGE_CHECK(ar_opened && ar_job->finish_layout(ar_result, [](const std::string&, std::span<const std::uint8_t>, bool) { return true; }, error));
        JAGE_CHECK(camera_owner(ar_result) == "cam" && std::ranges::find(ar_result.report_lines, camera_line) != ar_result.report_lines.end());
        JAGE_CHECK(b::set_app_setting(pr.settings(), "ios_ar", j::Value(), error) && pr.save(error));
    }
    // a package with C# opens like a game's: its code takes the game's NativeAOT compile (build.ios_csharp)
    JAGE_CHECK(write(p::join(cam, "source/Cam.csproj"), "<Project />"));
    JAGE_CHECK(write(p::join(cam, "package.json"), R"({"name":"cam","version":"1.0.0","licence":"MIT","assets":"assets","project":"source/Cam.csproj"})"));
    {
        b::BuildOptions o;
        std::unique_ptr<b::ExportJob> j3;
        JAGE_CHECK(job_open(j3, o, error));
    }
}

// Every key the engine's Info.plist holds, with every setting on, in every variant, is in the list a package may never set.
JAGE_TEST(ios, the_engine_plist_keys_cover_every_variant) {
    for (const i::Variant v : {i::Variant::Device, i::Variant::Simulator, i::Variant::Catalyst}) {
        i::Bundle bundle = sample(v);
        bundle.app.haptics = true;
        bundle.app.copyright = "SilentFuture";
        bundle.orientations = {"portrait"};
        j::Value parsed;
        std::string error;
        JAGE_CHECK(i::parse_plist(i::info_plist(bundle), parsed, error));
        for (const auto& [key, value] : parsed.as_object()) {
            (void)value;
            const bool listed = std::ranges::find(i::engine_plist_keys(), key) != i::engine_plist_keys().end();
            if (!listed) std::printf("    the engine writes %s, which engine_plist_keys does not list\n", key.c_str());
            JAGE_CHECK(listed || i::usage_key(key));
        }
    }
}

// build::run_tool reads both streams, adds its environment, and ends a call at its limit with the call and its last line in the error.
JAGE_TEST(ios, run_tool_reads_both_streams_adds_its_environment_and_ends_a_call_at_its_limit) {
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::vector<std::string> both = {"/c", "echo out %JAGE_RUN_TOOL%& echo err 1>&2"};
    const std::vector<std::string> slow = {"/c", "echo started& ping -n 30 127.0.0.1 >NUL"};
#else
    const std::string shell = "/bin/sh";
    const std::vector<std::string> both = {"-c", "echo out $JAGE_RUN_TOOL; echo err 1>&2"};
    const std::vector<std::string> slow = {"-c", "echo started; sleep 30"};
#endif
    b::ToolOptions o;
    o.environment = {{"JAGE_RUN_TOOL", "given"}};
    b::ToolRun r;
    std::string error;
    JAGE_CHECK(b::run_tool(p::ProgramClass::Toolchain, shell, both, 30, r, error, o) && r.exit_code == 0);
    JAGE_CHECK(r.output.find("out given") != std::string::npos && r.output.find("err") != std::string::npos);
    JAGE_CHECK(!b::run_tool(p::ProgramClass::Toolchain, shell, slow, 1, r, error) && r.timed_out);
    JAGE_CHECK(error.find("did not end within 1 s and was stopped, its last line: started") != std::string::npos);
    // a program that is not there says so in its output (POSIX) or does not start (Windows); a batch file is refused
    const std::string missing = p::join(p::current_directory(), "no-such-tool");
#if defined(_WIN32)
    JAGE_CHECK(!b::run_tool(p::ProgramClass::Toolchain, missing, {}, 5, r, error) && error.starts_with("cannot start "));
#else
    JAGE_CHECK(b::run_tool(p::ProgramClass::Toolchain, missing, {}, 5, r, error) && r.exit_code == 127 && r.output.starts_with(missing + ": cannot run it (errno "));
#endif
    JAGE_CHECK(!b::run_tool(p::ProgramClass::Toolchain, "tools/sign.CMD", {}, 5, r, error) && error.find("cmd.exe reads a .bat or .cmd program's line again") != std::string::npos);
}

// player.ios_ar: required or optional, omitted from app_settings_json when unset, requires player.usage.camera, writes arkit capability when required, and refuses required on Mac Catalyst.
JAGE_TEST(ios, player_ios_ar) {
    j::Value settings;
    j::ParseError perr;
    b::AppSettings app;
    std::string error;
    JAGE_CHECK(j::parse(R"({"player": {}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    JAGE_CHECK(b::app_settings_json(app).find("ios_ar") == nullptr);

    j::Value edited(j::Object{});
    JAGE_CHECK(b::set_app_setting(edited, "ios_ar", j::Value("required"), error));
    JAGE_CHECK(b::read_app_settings(edited, "Harbour", app, error));
    const j::Value json_req = b::app_settings_json(app);
    JAGE_CHECK(json_req.find("ios_ar") != nullptr && json_req.find("ios_ar")->as_string() == "required");
    JAGE_CHECK(!b::set_app_setting(edited, "ios_ar", j::Value("sometimes"), error) && has(error, "neither required nor optional"));
    JAGE_CHECK(b::set_app_setting(edited, "ios_ar", j::Value(), error) && edited.find("player")->find("ios_ar") == nullptr);

    // Info.plist: required appends arkit to UIRequiredDeviceCapabilities on Device/Simulator; optional leaves arkit out.
    JAGE_CHECK(j::parse(R"({"player": {"ios_ar": "required", "usage": {"camera": "ARKit camera tracking"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    for (const i::Variant v : {i::Variant::Device, i::Variant::Simulator}) {
        i::Bundle bundle = sample(v);
        bundle.app = app;
        const std::string plist = i::info_plist(bundle);
        JAGE_CHECK(has(plist, "<key>NSCameraUsageDescription</key>\n\t<string>ARKit camera tracking</string>"));
        JAGE_CHECK(has(plist, "<key>UIRequiredDeviceCapabilities</key>\n\t<array>\n\t\t<string>arm64</string>\n\t\t<string>metal</string>\n\t\t<string>arkit</string>\n\t</array>"));
    }

    JAGE_CHECK(j::parse(R"({"player": {"ios_ar": "optional", "usage": {"camera": "Optional AR view"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    for (const i::Variant v : {i::Variant::Device, i::Variant::Simulator}) {
        i::Bundle bundle = sample(v);
        bundle.app = app;
        const std::string plist = i::info_plist(bundle);
        JAGE_CHECK(has(plist, "<key>NSCameraUsageDescription</key>\n\t<string>Optional AR view</string>"));
        JAGE_CHECK(!has(plist, "<string>arkit</string>"));
    }

    // IosJob::open refusals: missing usage.camera for required/optional, and required on Mac Catalyst.
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const j::Value empty(j::Object{});
    const auto open_ios = [&](std::vector<std::pair<std::string, std::string>> opts, const b::AppSettings& s, std::string& err) {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.project = "Harbour";
        bo.exporter_options = std::move(opts);
        b::ExportInput in{&bo, "Harbour", "", ""};
        const std::unique_ptr<b::ExportJob> job = exporter->start(in);
        if (b::host_platform() == "macos" && !job->check_options(err)) return false;
        return job->open(empty, s, err);
    };

    for (const char* mode : {"required", "optional"}) {
        JAGE_CHECK(j::parse(std::string(R"({"player": {"ios_ar": ")") + mode + R"("}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
        JAGE_CHECK(!open_ios({}, app, error) && has(error, "player.usage.camera"));
        JAGE_CHECK(!open_ios({{"simulator", "on"}}, app, error) && has(error, "player.usage.camera"));
    }

    JAGE_CHECK(j::parse(R"({"player": {"ios_ar": "required", "usage": {"camera": "ARKit camera tracking"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    JAGE_CHECK(open_ios({}, app, error));
    JAGE_CHECK(open_ios({{"simulator", "on"}}, app, error));
    JAGE_CHECK(!open_ios({{"catalyst", "on"}}, app, error) && has(error, "Mac Catalyst"));
    {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.project = "Harbour";
        bo.exporter_options = {{"catalyst", "on"}};
        const std::unique_ptr<b::ExportJob> job = exporter->start(b::ExportInput{&bo, "Harbour", "", ""});
        error.clear();
        JAGE_CHECK(!job->open(empty, app, error) && has(error, "Mac Catalyst"));
    }

    JAGE_CHECK(j::parse(R"({"player": {"ios_ar": "optional", "usage": {"camera": "Optional AR view"}}})", settings, perr) && b::read_app_settings(settings, "Harbour", app, error));
    JAGE_CHECK(open_ios({{"catalyst", "on"}}, app, error));
}

// The launch screen colour comes from settings.splash (after the style's overlay and any profile override) and compiles into Assets.car as JageSplashBackground.
JAGE_TEST(ios, the_launch_screen_colour_and_asset_catalogue) {
    const auto close = [](double a, double b) { return std::fabs(a - b) <= 1e-5; };
    const auto parse = [](std::string_view text) {
        j::Value v;
        j::ParseError perr;
        JAGE_CHECK(j::parse(text, v, perr));
        return v;
    };
    const auto check_rgb = [&](const std::array<double, 3>& got, const std::array<double, 3>& want) {
        return close(got[0], want[0]) && close(got[1], want[1]) && close(got[2], want[2]);
    };
    // default settings: LightOnDark default background (5, 7, 10) / 255, matching splash::background_rgb
    const std::array<double, 3> def_rgb = i::launch_background_color(j::Value(j::Object{}));
    JAGE_CHECK(check_rgb(def_rgb, jage::splash::background_rgb(jage::splash::SplashSettings{})));
    JAGE_CHECK(check_rgb(def_rgb, {5.0 / 255.0, 7.0 / 255.0, 10.0 / 255.0}));
    JAGE_CHECK(jage::build::android::ApkSettings{}.background == jage::splash::kLightOnDarkBackground);
    // LightOnDark with overlay_opacity 1 halves a light background; overlay_opacity 0 and DarkOnLight keep it
    const j::Value light_dark = parse(R"({"splash": {"style": "LightOnDark", "overlay_opacity": 1.0, "background_color": [1.0, 0.972549, 0.92549, 1.0]}})");
    const std::array<double, 3> halved = i::launch_background_color(light_dark);
    JAGE_CHECK(check_rgb(halved, {0.5, 0.972549 * 0.5, 0.92549 * 0.5}));
    const j::Value no_overlay = parse(R"({"splash": {"style": "LightOnDark", "overlay_opacity": 0.0, "background_color": [1.0, 0.972549, 0.92549, 1.0]}})");
    JAGE_CHECK(check_rgb(i::launch_background_color(no_overlay), {1.0, 0.972549, 0.92549}));
    const j::Value dark_on_light_dark_bg = parse(R"({"splash": {"style": "DarkOnLight", "overlay_opacity": 0.5, "background_color": [0.2, 0.1, 0.0, 1.0]}})");
    double expected_dol[3] = {0.2, 0.1, 0.0};
    jage::splash::apply_overlay(jage::splash::SplashStyle::DarkOnLight, 0.5, expected_dol);
    JAGE_CHECK(check_rgb(i::launch_background_color(dark_on_light_dark_bg), {expected_dol[0], expected_dol[1], expected_dol[2]}));
    // profile override merges over project settings, as SplashStage::read_settings does
    const j::Value mobile_override = parse(R"({"splash": {"style": "DarkOnLight", "background_color": [1.0, 0.972549, 0.92549, 1.0]}})");
    const std::array<double, 3> overridden = i::launch_background_color(light_dark, &mobile_override);
    JAGE_CHECK(check_rgb(overridden, {1.0, 0.972549, 0.92549}));
    // the colours JSON is a universal sRGB colour with alpha 1 and no dark/light appearance split
    const j::Value color_json = parse(i::launch_color_set_json(overridden));
    const j::Value* colors = color_json.find("colors");
    JAGE_CHECK(colors != nullptr && colors->type() == j::Type::Array && colors->as_array().size() == 1);
    const j::Value& c0 = colors->as_array()[0];
    JAGE_CHECK(c0.find("idiom")->as_string() == "universal" && c0.find("appearances") == nullptr);
    JAGE_CHECK(c0.find("color")->find("color-space")->as_string() == "srgb" && c0.find("color")->find("components")->find("alpha")->as_string() == "1.000000000");
    // Catalyst never compiles an iOS launch screen catalogue
    std::vector<std::uint8_t> car;
    std::string error;
    JAGE_CHECK(!i::compile_launch_color_catalog(i::Variant::Catalyst, def_rgb, car, error) && has(error, "Mac Catalyst"));
    if (b::host_platform() != "macos") JAGE_CHECK(!i::compile_launch_color_catalog(i::Variant::Device, def_rgb, car, error) && has(error, "macOS only"));
    if (!macos_part("the launch screen's Assets.car compiled by actool and read back by assetutil")) return;
    const b::Exporter* exporter = b::find_exporter("ios");
    JAGE_CHECK(exporter != nullptr);
    if (exporter == nullptr) return;
    const jage::test::TempDir temp("ios-launch-color");
    const std::string proj = p::join(temp.path(), "game");
    JAGE_CHECK(jage::scene::Project::create(proj, "Launch Game", error));
    const auto read_car_color = [&](const std::vector<std::uint8_t>& bytes, std::string_view tag, std::array<double, 4>& rgba) {
        const std::string car_path = p::join(temp.path(), std::string(tag) + ".car");
        if (!p::write_file(car_path, bytes)) return false;
        const std::string_view args[] = {"--info", car_path};
        p::ProcessResult r;
        if (!p::run_process(p::ProgramClass::Toolchain, "/usr/bin/assetutil", args, r) || r.exit_code != 0) return false;
        j::Value doc;
        j::ParseError perr;
        if (!j::parse(r.stdout_text, doc, perr) || doc.type() != j::Type::Array) return false;
        for (const j::Value& item : doc.as_array()) {
            const j::Value* type = item.find("AssetType");
            const j::Value* name = item.find("Name");
            if (type == nullptr || name == nullptr || type->as_string() != "Color" || name->as_string() != i::kLaunchColorName) continue;
            const j::Value* cs = item.find("Colorspace");
            const j::Value* idiom = item.find("Idiom");
            const j::Value* comps = item.find("Color components");
            if (cs == nullptr || idiom == nullptr || comps == nullptr || comps->type() != j::Type::Array || comps->as_array().size() != 4) return false;
            if (cs->as_string() != "srgb" || idiom->as_string() != "universal") return false;
            for (std::size_t k = 0; k < 4; ++k) rgba[k] = comps->as_array()[k].as_double();
            return true;
        }
        return false;
    };
    const auto run_case = [&](std::vector<std::pair<std::string, std::string>> opts, const j::Value& proj_settings, const j::Value* prof_settings,
                              std::vector<b::LayoutFile>& meta, std::string& plist) {
        b::BuildOptions bo;
        bo.platform = "ios";
        bo.exporter_options = std::move(opts);
        b::ExportInput in;
        in.options = &bo;
        in.project = proj;
        in.out = p::join(temp.path(), "out");
        in.profile_settings = prof_settings;
        const std::unique_ptr<b::ExportJob> job = exporter->start(in);
        b::AppSettings app;
        app.name = "Launch Game";
        app.version = "1.0";
        app.category = "public.app-category.games";
        app.identifier = "de.silentfuture.launchgame";
        if (!job->check_options(error) || !job->open(proj_settings, app, error) || !job->meta_files(meta, error)) return false;
        b::BuildResult res;
        res.build_id = std::string(64, 'b');
        return job->finish_layout(res, [&](const std::string& path, std::span<const std::uint8_t> bytes, bool) {
            if (path.ends_with("Info.plist")) plist.assign(bytes.begin(), bytes.end());
            return true;
        }, error);
    };
    const auto find_car = [](const std::vector<b::LayoutFile>& meta) -> const b::LayoutFile* {
        for (const b::LayoutFile& f : meta) if (f.path == "Assets.car") return &f;
        return nullptr;
    };
    // Device with default splash: UILaunchScreen UIColorName + Assets.car read back through assetutil
    std::vector<b::LayoutFile> dev_meta, dev_meta_2;
    std::string dev_plist, dev_plist_2;
    JAGE_CHECK(run_case({}, j::Value(j::Object{}), nullptr, dev_meta, dev_plist));
    JAGE_CHECK(run_case({}, j::Value(j::Object{}), nullptr, dev_meta_2, dev_plist_2));
    const b::LayoutFile* dev_car = find_car(dev_meta);
    const b::LayoutFile* dev_car_2 = find_car(dev_meta_2);
    JAGE_CHECK(dev_car != nullptr && !dev_car->bytes.empty() && dev_car_2 != nullptr && dev_car->bytes == dev_car_2->bytes);
    JAGE_CHECK(has(dev_plist, "<key>UILaunchScreen</key>\n\t<dict>\n\t\t<key>UIColorName</key>\n\t\t<string>JageSplashBackground</string>\n\t</dict>"));
    std::array<double, 4> got_rgba{};
    JAGE_CHECK(read_car_color(dev_car->bytes, "dev-default", got_rgba));
    JAGE_CHECK(close(got_rgba[0], def_rgb[0]) && close(got_rgba[1], def_rgb[1]) && close(got_rgba[2], def_rgb[2]) && close(got_rgba[3], 1.0));
    // Simulator with LightOnDark overlay halving a warm light background
    std::vector<b::LayoutFile> sim_meta;
    std::string sim_plist;
    JAGE_CHECK(run_case({{"simulator", "on"}}, light_dark, nullptr, sim_meta, sim_plist));
    const b::LayoutFile* sim_car = find_car(sim_meta);
    JAGE_CHECK(sim_car != nullptr && !sim_car->bytes.empty() && has(sim_plist, "<string>JageSplashBackground</string>"));
    JAGE_CHECK(read_car_color(sim_car->bytes, "sim-halved", got_rgba));
    JAGE_CHECK(close(got_rgba[0], halved[0]) && close(got_rgba[1], halved[1]) && close(got_rgba[2], halved[2]) && close(got_rgba[3], 1.0));
    // Profile override (DarkOnLight warm cream) overrides the project's halved LightOnDark colour
    std::vector<b::LayoutFile> prof_meta;
    std::string prof_plist;
    JAGE_CHECK(run_case({}, light_dark, &mobile_override, prof_meta, prof_plist));
    const b::LayoutFile* prof_car = find_car(prof_meta);
    JAGE_CHECK(prof_car != nullptr && !prof_car->bytes.empty() && read_car_color(prof_car->bytes, "dev-profile", got_rgba));
    JAGE_CHECK(close(got_rgba[0], overridden[0]) && close(got_rgba[1], overridden[1]) && close(got_rgba[2], overridden[2]) && close(got_rgba[3], 1.0));
    // Catalyst omits both Assets.car and UILaunchScreen
    std::vector<b::LayoutFile> cat_meta;
    std::string cat_plist;
    JAGE_CHECK(run_case({{"catalyst", "on"}}, light_dark, nullptr, cat_meta, cat_plist));
    JAGE_CHECK(find_car(cat_meta) == nullptr && !has(cat_plist, "UILaunchScreen"));
}
