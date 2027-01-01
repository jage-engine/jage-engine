// The Android client's host side: manifest, asset index, zip, settings and what a build without the SDK says (manual 28, "Android").
#include <cstdio>
#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "android_translate.hpp"
#include "archive_fixture.hpp"
#include "package_fixture.hpp"
#include "shader_census.hpp"
#include "jage/assets/image.hpp"
#include "jage/build/android.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/core/command.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace a = jage::build::android;
namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {

j::Value parse(std::string_view text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::uint32_t le16(const std::vector<std::uint8_t>& b, std::size_t at) { return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8); }
std::uint32_t le32(const std::vector<std::uint8_t>& b, std::size_t at) { return le16(b, at) | (le16(b, at + 2) << 16); }

// A project and two Android stand-in runtimes (arm64-v8a and armeabi-v7a): runtime.json, the player library and a shader source.
struct Fixture {
    std::optional<jage::test::TempDir> dir_owner;
    std::string dir, project, runtime, runtime32, out;
};
Fixture make_fixture(std::string_view tag) {
    Fixture f;
    f.dir_owner.emplace(tag, false);
    f.dir = f.dir_owner->path();
    f.project = p::join(f.dir, "project");
    f.runtime = p::join(f.dir, "runtime-arm64");
    f.runtime32 = p::join(f.dir, "runtime-arm32");
    f.out = p::join(f.dir, "out");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(f.project, "Droid Test", error));
    for (const auto& [dir, abi] : {std::pair{f.runtime, "arm64-v8a"}, std::pair{f.runtime32, "armeabi-v7a"}}) {
        JAGE_CHECK(p::create_directories(p::join(dir, "shaders")));
        JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), std::string(R"({"platform": "android", "abi": ")") + abi + R"(", "commit": ")" + jage::build::engine_commit_name() + R"(", "version": ")" + jage::build::engine_version_name() + R"(", "shaders": "precompiled", "graphics": "none", "manifest_key": ""})"));
        JAGE_CHECK(p::write_text(p::join(dir, "libjage_player.so"), "stand-in player jage-manifest-key=\n") && p::write_text(p::join(dir, "shaders/a.slang"), "// a\n"));
    }
    return f;
}

b::BuildOptions android_options(const Fixture& f) {
    b::BuildOptions o;
    o.project = f.project;
    o.platform = "android";
    o.out = f.out;
    o.runtimes = {f.runtime, f.runtime32};
    return o;
}

}  // namespace

JAGE_TEST(android, framework_enables_only_scoped_save_backup) {
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(parse("{}"), "harbour", app, error));
    JAGE_CHECK(a::read_apk_settings(parse("{}"), app, 1, false, apk, error));
    JAGE_CHECK(has(a::manifest_xml(apk), "android:allowBackup=\"false\""));
    JAGE_CHECK(a::read_apk_settings(parse(R"({"framework":true})"), app, 1, false, apk, error));
    const auto manifest = a::manifest_xml(apk);
    const std::string include = R"(<include domain="file" path="jage-persistent/jage-storage/local"/>)";
    JAGE_CHECK(has(a::backup_xml(apk, false), "<full-backup-content>" + include + "</full-backup-content>"));
    JAGE_CHECK(has(a::backup_xml(apk, true), "<cloud-backup>" + include + "</cloud-backup><device-transfer>" + include + "</device-transfer>"));
    JAGE_CHECK(has(manifest, "android:allowBackup=\"true\"") && has(manifest, "android:fullBackupContent=\"@xml/jage_backup\"") &&
               has(manifest, "android:dataExtractionRules=\"@xml/jage_extraction\""));
}

// The manifest carries what the acceptance reads with aapt2: package, minSdk 25, the target SDK, the activity and its library.
JAGE_TEST(android, the_manifest_names_the_shell_its_library_and_the_sdk_levels) {
    b::AppSettings app;
    std::string error;
    JAGE_CHECK(b::read_app_settings(parse(R"({"player": {"product_name": "Wald & Tier", "company_name": "Silent Future", "version": "2.1", "orientation": "portrait"}, "splash": {"background_color": [0.0, 0.5, 1.0, 1.0]}})"), "x", app, error));
    a::ApkSettings s;
    JAGE_CHECK(a::read_apk_settings(parse(R"({"splash": {"background_color": [0.0, 0.5, 1.0, 1.0]}})"), app, 7, false, s, error));
    JAGE_CHECK(s.package == "com.silent_future.wald_tier" && s.version_code == 7 && s.orientation == "portrait");
    const std::string m = a::manifest_xml(s);
    JAGE_CHECK(has(m, "package=\"com.silent_future.wald_tier\"") && has(m, "android:versionCode=\"7\"") && has(m, "android:versionName=\"2.1\""));
    JAGE_CHECK(a::kMinSdk == 25 && has(m, "android:minSdkVersion=\"25\"") && has(m, "android:targetSdkVersion=\"" + std::to_string(a::kTargetSdk) + "\""));
    JAGE_CHECK(has(m, "android:label=\"Wald &amp; Tier\"") && has(m, "android:enableOnBackInvokedCallback=\"true\"") && has(m, "android:hasCode=\"true\"") && has(m, "android:extractNativeLibs=\"false\"") && !has(m, "debuggable"));
    JAGE_CHECK(has(m, "        <meta-data android:name=\"io.jage.engine\" android:value=\"JAGE Engine " + std::string(jage::core::version_string()) + "\"/>\n"));
    JAGE_CHECK(has(m, "<activity android:name=\"io.jage.shell.JageActivity\" android:exported=\"true\"") && has(m, "android:screenOrientation=\"portrait\""));
    JAGE_CHECK(has(m, "android:launchMode=\"singleTask\" android:hardwareAccelerated=\"false\" android:configChanges="));
    JAGE_CHECK(has(m, "android:configChanges=\"orientation|screenSize|screenLayout|smallestScreenSize|keyboard|keyboardHidden|navigation|density|uiMode\""));
    JAGE_CHECK(has(m, "<meta-data android:name=\"android.app.lib_name\" android:value=\"jage_player\"/>") && has(m, "android.intent.action.MAIN") && has(m, "android.intent.category.LAUNCHER"));
    // the window's background is the splash's colour; a development build is debuggable
    JAGE_CHECK(has(a::theme_xml(s), "<color name=\"jage_background\">#FF0080FF</color>") && has(a::theme_xml(s), "@android:style/Theme.DeviceDefault.NoActionBar.Fullscreen"));
    JAGE_CHECK(a::read_apk_settings(parse("{}"), app, 0, true, s, error) && s.version_code == 1 && has(a::manifest_xml(s), "android:debuggable=\"true\"") && has(a::theme_xml(s), "#FF05070A"));
    // Android 12 and newer: the system's starting window is the splash colour without an icon, so the start reads as one picture
    const std::string v31 = a::theme_v31_xml(s);
    JAGE_CHECK(has(v31, "<item name=\"android:windowSplashScreenBackground\">@color/jage_background</item>") && has(v31, "<item name=\"android:windowSplashScreenAnimatedIcon\">@android:color/transparent</item>"));
    JAGE_CHECK(has(v31, "<item name=\"android:windowBackground\">@color/jage_background</item>") && has(v31, "name=\"JageTheme\""));
    // Android versionName is free text: values Apple bundles refuse still reach AndroidManifest.xml
    for (const char* free_ver : {"1.0-beta", "2.3.4.5"}) {
        b::AppSettings free_app;
        JAGE_CHECK(b::read_app_settings(parse(std::string(R"({"player": {"version": ")") + free_ver + R"("}})"), "x", free_app, error));
        JAGE_CHECK(a::read_apk_settings(parse("{}"), free_app, 1, false, s, error) && has(a::manifest_xml(s), std::string("android:versionName=\"") + free_ver + "\""));
    }
}

// The package: player.android_package, else the bundle identifier made a Java package; the editor's app.set takes both fields.
JAGE_TEST(android, the_package_and_the_orientation_come_from_the_project) {
    JAGE_CHECK(a::valid_package("de.silentfuture.forest") && a::valid_package("a.b_2"));
    JAGE_CHECK(!a::valid_package("forest") && !a::valid_package("de.9lives") && !a::valid_package("com.example.new") && !a::valid_package("de.silent-future") && !a::valid_package("de..x"));
    JAGE_CHECK(a::package_from_identifier("com.silent-future.9lives") == "com.silent_future.a9lives" && a::package_from_identifier("com.new.Game") == "com.new_.game");
    j::Value settings = parse("{}");
    std::string error;
    JAGE_CHECK(b::set_app_setting(settings, "android_package", j::Value("de.silentfuture.forest"), error) && b::set_app_setting(settings, "orientation", j::Value("sensorLandscape"), error));
    b::AppSettings app;
    JAGE_CHECK(b::read_app_settings(settings, "x", app, error) && app.android_package == "de.silentfuture.forest" && app.orientation == "sensorLandscape");
    JAGE_CHECK(b::app_settings_json(app).find("android_package")->as_string() == "de.silentfuture.forest");
    JAGE_CHECK(!b::set_app_setting(settings, "android_package", j::Value("de.silent-future"), error) && has(error, "Android package"));
    JAGE_CHECK(!b::set_app_setting(settings, "orientation", j::Value("upside"), error) && has(error, "sensorPortrait"));
}

// Acceptance: every android:screenOrientation value of the activity element's page is a valid setting and reaches the manifest as written.
JAGE_TEST(android, every_documented_screen_orientation_reaches_the_manifest) {
    for (const char* value : {"unspecified", "behind", "landscape", "portrait", "reverseLandscape", "reversePortrait", "sensorLandscape", "sensorPortrait", "userLandscape", "userPortrait", "sensor",
                              "fullSensor", "nosensor", "user", "fullUser", "locked"}) {
        j::Value settings = parse("{}");
        std::string error;
        b::AppSettings app;
        a::ApkSettings s;
        JAGE_CHECK(b::set_app_setting(settings, "orientation", j::Value(value), error) && b::read_app_settings(settings, "x", app, error));
        JAGE_CHECK(a::read_apk_settings(parse("{}"), app, 1, false, s, error) && has(a::manifest_xml(s), std::string("android:screenOrientation=\"") + value + "\""));
    }
}

// Acceptance: keep_screen_on is a boolean application setting that follows the kiosk shell until it is set.
JAGE_TEST(android, keep_screen_on_follows_the_kiosk_until_it_is_set) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.keep_screen_on && !b::app_settings_json(app).find("keep_screen_on")->as_bool());
    JAGE_CHECK(b::set_app_setting(settings, "android_kiosk", j::Value(true), error) && b::read_app_settings(settings, "Game", app, error) && app.keep_screen_on);
    JAGE_CHECK(b::set_app_setting(settings, "keep_screen_on", j::Value(false), error) && b::read_app_settings(settings, "Game", app, error) && !app.keep_screen_on);
    JAGE_CHECK(!b::set_app_setting(settings, "keep_screen_on", j::Value("yes"), error) && has(error, "boolean"));
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"keep_screen_on":1}})"), "Game", app, error) && has(error, "boolean"));
    a::ApkSettings apk;
    JAGE_CHECK(b::set_app_setting(settings, "keep_screen_on", j::Value(true), error) && b::read_app_settings(settings, "Game", app, error) &&
               a::read_apk_settings(settings, app, 0, false, apk, error) && apk.keep_screen_on);
    const auto lit = a::shell_sources(apk);
    JAGE_CHECK(!lit.empty() && has(lit[0].text, "FLAG_KEEP_SCREEN_ON") && has(lit[0].text, "onCreate"));
    apk.keep_screen_on = false;
    const auto dark = a::shell_sources(apk);
    JAGE_CHECK(!dark.empty() && !has(dark[0].text, "FLAG_KEEP_SCREEN_ON"));
}

// Acceptance: player.speech, false by default, adds JageSpeech and the TTS_SERVICE query and nothing else; false leaves both as before.
JAGE_TEST(android, speech_is_a_boolean_setting_that_adds_only_the_speech_class_and_its_query) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.speech && !b::app_settings_json(app).find("speech")->as_bool());
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "speech") != fields.end());
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.speech);
    const std::string manifest = a::manifest_xml(apk);
    const auto sources = a::shell_sources(apk);
    JAGE_CHECK(!has(manifest, "TTS_SERVICE") && !has(manifest, "<queries>") && sources.size() == 2 && sources[0].file == "JageActivity.java" && sources[1].file == "JageCallback.java");
    JAGE_CHECK(!b::set_app_setting(settings, "speech", j::Value("yes"), error) && has(error, "boolean"));
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"speech":1}})"), "Game", app, error) && has(error, "player.speech is not a boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "speech", j::Value(true), error) && b::read_app_settings(settings, "Game", app, error) && app.speech &&
               b::app_settings_json(app).find("speech")->as_bool() && a::read_apk_settings(settings, app, 0, false, apk, error) && apk.speech);
    const std::string spoken = a::manifest_xml(apk);
    JAGE_CHECK(has(spoken, "    <queries>\n        <intent>\n            <action android:name=\"android.intent.action.TTS_SERVICE\"/>\n        </intent>\n    </queries>\n    <application "));
    std::string without = spoken;
    if (const std::size_t q = without.find("    <queries>"); q != std::string::npos) without.erase(q, without.find("    <application ") - q);
    JAGE_CHECK(without == manifest);
    const auto with_speech = a::shell_sources(apk);
    JAGE_CHECK(with_speech.size() == 3);
    if (with_speech.size() != 3) return;
    JAGE_CHECK(with_speech[0].text == sources[0].text && with_speech[2].file == "JageSpeech.java");
    for (const char* member : {"public final class JageSpeech extends UtteranceProgressListener implements TextToSpeech.OnInitListener", "public JageSpeech(Context context)",
                               "public long[] next(long waitMs)", "public synchronized String voices()",
                               "public synchronized int start(long key, String text, int from, String voice, float rate, float pitch, float volume)",
                               "public synchronized int warm(long key, String voice)", "public synchronized void stop()", "public void close()", "public void onRangeStart(String id, int start, int end, int frame)"})
        JAGE_CHECK(has(with_speech[2].text, member));
    apk.kiosk = true;
    const auto kiosk = a::shell_sources(apk);
    JAGE_CHECK(kiosk.size() == 5 && kiosk.back().file == "JageSpeech.java");
    apk.ar = "required";
    const std::string ar = a::manifest_xml(apk);
    const std::size_t queries = ar.find("<queries>");
    JAGE_CHECK(queries != std::string::npos && ar.find("<queries>", queries + 1) == std::string::npos && ar.find("TTS_SERVICE") > queries &&
               ar.find("TTS_SERVICE") < ar.find("</queries>") && has(ar, "com.google.android.play.core.install.BIND_INSTALL_SERVICE"));
    JAGE_CHECK(b::set_app_setting(settings, "speech", j::Value(), error) && settings.find("player")->find("speech") == nullptr);
}

// Acceptance: player.share, false by default, adds JageShare, its provider, the activity's permission dialog and the storage permission up to API 28.
JAGE_TEST(android, share_adds_the_gallery_and_sheet_classes_the_provider_and_the_storage_permission_up_to_api_28) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.share && !b::app_settings_json(app).find("share")->as_bool());
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.share);
    const std::string plain = a::manifest_xml(apk);
    const auto sources = a::shell_sources(apk);
    JAGE_CHECK(!has(plain, "WRITE_EXTERNAL_STORAGE") && !has(plain, "<provider") && sources.size() == 2 && !has(sources[0].text, "jagePermission"));
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"share":"yes"}})"), "Game", app, error) && has(error, "player.share is not a boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "share", j::Value(true), error) && b::read_app_settings(settings, "Game", app, error) && app.share &&
               a::read_apk_settings(settings, app, 0, false, apk, error) && apk.share);
    const std::string shared = a::manifest_xml(apk);
    JAGE_CHECK(has(shared, "    <uses-permission android:name=\"android.permission.WRITE_EXTERNAL_STORAGE\" android:maxSdkVersion=\"28\"/>\n"));
    JAGE_CHECK(has(shared, "        <provider android:name=\"io.jage.shell.JageShareProvider\" android:authorities=\"" + apk.package +
                               ".jageshare\" android:exported=\"false\" android:grantUriPermissions=\"true\"/>\n    </application>"));
    const auto with_share = a::shell_sources(apk);
    JAGE_CHECK(with_share.size() == 4);
    if (with_share.size() != 4) return;
    JAGE_CHECK(with_share[2].file == "JageShare.java" && with_share[3].file == "JageShareProvider.java");
    JAGE_CHECK(has(with_share[0].text, "public int jagePermission(String permission)") && has(with_share[0].text, "import android.content.pm.PackageManager;") &&
               !has(with_share[0].text, "jageDisplay"));
    for (const char* member : {"public static synchronized String take()", "MediaStore.MediaColumns.RELATIVE_PATH", "MediaStore.MediaColumns.IS_PENDING", "Build.VERSION.SDK_INT >= 29",
                               "public static void save(final Activity activity, final long id, final String path, final String name, final String mime, final String album, final boolean video)",
                               "values.put(MediaStore.MediaColumns.RELATIVE_PATH, album == null ? top : top + \"/\" + album);", "final File folder = album == null ? top : new File(top, album);",
                               "public static void share(final Activity activity, final long id, final String subject, final String text, final String[] paths, final String[] mimes)",
                               "Intent.EXTRA_SUBJECT", "Intent.EXTRA_STREAM", "Intent.FLAG_GRANT_READ_URI_PERMISSION", "Intent.EXTRA_CHOSEN_COMPONENT"})
        JAGE_CHECK(has(with_share[2].text, member));
    JAGE_CHECK(has(with_share[3].text, "public final class JageShareProvider extends ContentProvider") && has(with_share[3].text, "MODE_READ_ONLY"));
    apk.ar = "required";
    const auto ar = a::shell_sources(apk);
    JAGE_CHECK(!ar.empty() && has(ar[0].text, "jageDisplay") && ar[0].text.find("public int jagePermission") == ar[0].text.rfind("public int jagePermission"));
    JAGE_CHECK(b::set_app_setting(settings, "share", j::Value(), error) && settings.find("player")->find("share") == nullptr);
    // with the Android SDK and a JDK: the share shell compiles against the platform and dexes at the engine's min-api
    a::Tools tools;
    std::string missing;
    if (!a::find_tools("", "", "", tools, missing)) return;
    const jage::test::TempDir tmp("android-shell-share-compile", false);
    const std::string java_dir = p::join(tmp.path(), "java/io/jage/shell"), classes = p::join(tmp.path(), "classes"), dex_dir = p::join(tmp.path(), "dex");
    JAGE_CHECK(p::create_directories(java_dir) && p::create_directories(classes) && p::create_directories(dex_dir));
    apk.ar.clear();
    std::vector<std::string> paths;
    for (const a::JavaSource& src : a::shell_sources(apk)) {
        paths.push_back(p::join(java_dir, src.file));
        JAGE_CHECK(p::write_text(paths.back(), src.text));
    }
    std::vector<std::string_view> javac = {"--release", "11", "-encoding", "UTF-8", "-implicit:none", "-classpath", tools.android_jar, "-d", classes};
    javac.insert(javac.end(), paths.begin(), paths.end());
    p::ProcessResult jc;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.javac, javac, jc) && jc.exit_code == 0);
    std::vector<p::FileInfo> built;
    JAGE_CHECK(p::list_directory(p::join(classes, "io/jage/shell"), built) && built.size() >= 3);
    const std::string min_api = std::to_string(a::kMinSdk);
    std::vector<std::string> class_files;
    for (const p::FileInfo& f : built) class_files.push_back(p::join(classes, "io/jage/shell/" + f.name));
    std::vector<std::string_view> d8 = {"-cp", tools.d8_jar, "com.android.tools.r8.D8", "--release", "--min-api", min_api, "--lib", tools.android_jar, "--output", dex_dir};
    d8.insert(d8.end(), class_files.begin(), class_files.end());
    p::ProcessResult dx;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.java, d8, dx) && dx.exit_code == 0 && p::exists(p::join(dex_dir, "classes.dex")));
}

// Acceptance: player.haptics, false by default, adds JageHaptics and the VIBRATE permission, and nothing else.
JAGE_TEST(android, haptics_adds_the_vibrator_class_and_the_vibrate_permission_only_when_set) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.haptics && !b::app_settings_json(app).find("haptics")->as_bool());
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.haptics);
    const std::string plain = a::manifest_xml(apk);
    JAGE_CHECK(!has(plain, "android.permission.VIBRATE") && a::shell_sources(apk).size() == 2);
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"haptics":1}})"), "Game", app, error) && has(error, "player.haptics is not a boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "haptics", j::Value(true), error) && b::read_app_settings(settings, "Game", app, error) && app.haptics &&
               a::read_apk_settings(settings, app, 0, false, apk, error) && apk.haptics);
    const std::string vibrating = a::manifest_xml(apk);
    JAGE_CHECK(has(vibrating, "    <uses-permission android:name=\"android.permission.VIBRATE\"/>\n") && vibrating.find("VIBRATE") < vibrating.find("<application "));
    JAGE_CHECK(vibrating.size() == plain.size() + std::string_view("    <uses-permission android:name=\"android.permission.VIBRATE\"/>\n").size());
    const auto sources = a::shell_sources(apk);
    JAGE_CHECK(sources.size() == 3 && !has(sources[0].text, "jagePermission"));
    if (sources.size() != 3) return;
    JAGE_CHECK(sources[2].file == "JageHaptics.java");
    for (const char* member : {"public static synchronized int state(final Activity activity)", "public static void play(final int kind, final int style, final int ms)",
                               "Settings.System.HAPTIC_FEEDBACK_ENABLED", "Context.VIBRATOR_MANAGER_SERVICE", "Build.VERSION.SDK_INT >= 29", "VibrationEffect.createPredefined",
                               "VibrationEffect.createOneShot", "Build.VERSION.SDK_INT < 26", "v.vibrate(ms)", "VibrationAttributes.USAGE_TOUCH", "VibrationEffect.EFFECT_TICK",
                               "VibrationEffect.EFFECT_HEAVY_CLICK", "new HandlerThread(\"jage-haptics\")"})
        JAGE_CHECK(has(sources[2].text, member));
    JAGE_CHECK(b::set_app_setting(settings, "haptics", j::Value(), error) && settings.find("player")->find("haptics") == nullptr);
    // with the Android SDK and a JDK: the haptics class compiles against the platform and dexes at the engine's min-api
    a::Tools tools;
    std::string missing;
    if (!a::find_tools("", "", "", tools, missing)) return;
    const jage::test::TempDir tmp("android-shell-haptics-compile", false);
    const std::string java_dir = p::join(tmp.path(), "java/io/jage/shell"), classes = p::join(tmp.path(), "classes"), dex_dir = p::join(tmp.path(), "dex");
    JAGE_CHECK(p::create_directories(java_dir) && p::create_directories(classes) && p::create_directories(dex_dir));
    std::vector<std::string> paths;
    for (const a::JavaSource& src : sources) {
        paths.push_back(p::join(java_dir, src.file));
        JAGE_CHECK(p::write_text(paths.back(), src.text));
    }
    std::vector<std::string_view> javac = {"--release", "11", "-encoding", "UTF-8", "-implicit:none", "-classpath", tools.android_jar, "-d", classes};
    javac.insert(javac.end(), paths.begin(), paths.end());
    p::ProcessResult jc;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.javac, javac, jc) && jc.exit_code == 0);
    std::vector<p::FileInfo> built;
    JAGE_CHECK(p::list_directory(p::join(classes, "io/jage/shell"), built) && built.size() >= 2);
    const std::string min_api = std::to_string(a::kMinSdk);
    std::vector<std::string> class_files;
    for (const p::FileInfo& f : built) class_files.push_back(p::join(classes, "io/jage/shell/" + f.name));
    std::vector<std::string_view> d8 = {"-cp", tools.d8_jar, "com.android.tools.r8.D8", "--release", "--min-api", min_api, "--lib", tools.android_jar, "--output", dex_dir};
    d8.insert(d8.end(), class_files.begin(), class_files.end());
    p::ProcessResult dx;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.java, d8, dx) && dx.exit_code == 0 && p::exists(p::join(dex_dir, "classes.dex")));
}

JAGE_TEST(android, kiosk_is_a_boolean_application_setting_off_by_default) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.android_kiosk);
    JAGE_CHECK(!b::app_settings_json(app).find("android_kiosk")->as_bool());
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "android_kiosk") != fields.end());
    JAGE_CHECK(b::set_app_setting(settings, "android_kiosk", j::Value(true), error));
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.android_kiosk && b::app_settings_json(app).find("android_kiosk")->as_bool());
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && apk.kiosk);
    const std::string before = j::write(settings);
    JAGE_CHECK(!b::set_app_setting(settings, "android_kiosk", j::Value("true"), error) && has(error, "boolean") && j::write(settings) == before);
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"android_kiosk":1}})"), "Game", app, error) && has(error, "boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "android_kiosk", j::Value(false), error));
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.android_kiosk);
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.kiosk);
    JAGE_CHECK(b::set_app_setting(settings, "android_kiosk", j::Value(), error) && settings.find("player")->find("android_kiosk") == nullptr);
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.android_kiosk);
}

JAGE_TEST(android, kiosk_adds_only_its_admin_home_boot_and_development_policy) {
    a::ApkSettings s;
    s.package = "com.example.game";
    const std::string ordinary = a::manifest_xml(s);
    for (const char* absent : {"receiver", "device_admin", "permission", "category.HOME", "category.DEFAULT", "testOnly", "BOOT_COMPLETED"}) JAGE_CHECK(!has(ordinary, absent));
    JAGE_CHECK(a::device_admin_xml(s).empty() && a::device_owner_command(s).empty());
    s.kiosk = true;
    const std::string kiosk = a::manifest_xml(s);
    JAGE_CHECK(has(kiosk, "<uses-permission android:name=\"android.permission.RECEIVE_BOOT_COMPLETED\"/>"));
    JAGE_CHECK(has(kiosk, "<receiver android:name=\"io.jage.shell.JageDeviceAdminReceiver\" android:permission=\"android.permission.BIND_DEVICE_ADMIN\" android:exported=\"true\">"));
    JAGE_CHECK(has(kiosk, "<meta-data android:name=\"android.app.device_admin\" android:resource=\"@xml/device_admin\"/>"));
    JAGE_CHECK(has(kiosk, "android.app.action.DEVICE_ADMIN_ENABLED") && has(kiosk, "android.intent.category.HOME") && has(kiosk, "android.intent.category.DEFAULT") && has(kiosk, "android.intent.category.LAUNCHER"));
    JAGE_CHECK(has(kiosk, "<receiver android:name=\"io.jage.shell.JageBootReceiver\" android:exported=\"false\">") && has(kiosk, "android.intent.action.BOOT_COMPLETED"));
    JAGE_CHECK(!has(kiosk, "directBootAware") && !has(kiosk, "LOCKED_BOOT_COMPLETED") && !has(kiosk, "testOnly") && !has(kiosk, "debuggable"));
    JAGE_CHECK(a::device_admin_xml(s) == "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<device-admin xmlns:android=\"http://schemas.android.com/apk/res/android\">\n    <uses-policies/>\n</device-admin>\n");
    JAGE_CHECK(a::device_owner_command(s) == "adb -s <serial> shell dpm set-device-owner com.example.game/io.jage.shell.JageDeviceAdminReceiver");
    JAGE_CHECK(a::device_owner_command(s, "R5CX") == "adb -s R5CX shell dpm set-device-owner com.example.game/io.jage.shell.JageDeviceAdminReceiver");
    s.debuggable = true;
    JAGE_CHECK(has(a::manifest_xml(s), "android:testOnly=\"true\"") && has(a::manifest_xml(s), "android:debuggable=\"true\""));
    s.kiosk = false;
    JAGE_CHECK(has(a::manifest_xml(s), "android:testOnly=\"true\"") && has(a::manifest_xml(s), "android:debuggable=\"true\""));
    s.debuggable = false;
    JAGE_CHECK(a::manifest_xml(s) == ordinary);
}

// Acceptance: every development APK carries android:testOnly with or without the kiosk, a release APK never does, and player.android_test_only false takes it off a development APK.
JAGE_TEST(android, a_development_apk_is_test_only_and_the_setting_turns_it_off) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    const auto manifest = [&](bool development) {
        return b::read_app_settings(settings, "Game", app, error) && a::read_apk_settings(settings, app, 0, development, apk, error) ? a::manifest_xml(apk) : std::string("unreadable");
    };
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "android_test_only") != fields.end());
    JAGE_CHECK(has(manifest(true), "android:testOnly=\"true\"") && has(manifest(true), "android:debuggable=\"true\"") && !apk.kiosk);
    JAGE_CHECK(!has(manifest(false), "testOnly") && !has(manifest(false), "debuggable"));
    const j::Value json = b::app_settings_json(app);
    const j::Value* shown = json.find("android_test_only");
    JAGE_CHECK(shown != nullptr && shown->as_bool());
    JAGE_CHECK(b::set_app_setting(settings, "android_test_only", j::Value(false), error));
    JAGE_CHECK(!has(manifest(true), "testOnly") && has(manifest(true), "android:debuggable=\"true\"") && !has(manifest(false), "testOnly"));
    JAGE_CHECK(b::set_app_setting(settings, "android_kiosk", j::Value(true), error) && !has(manifest(true), "testOnly") && apk.kiosk);
    JAGE_CHECK(b::set_app_setting(settings, "android_test_only", j::Value(true), error) && has(manifest(true), "android:testOnly=\"true\"") && apk.kiosk && !has(manifest(false), "testOnly"));
    const std::string before = j::write(settings);
    JAGE_CHECK(!b::set_app_setting(settings, "android_test_only", j::Value("yes"), error) && has(error, "boolean") && j::write(settings) == before);
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"android_test_only":1}})"), "Game", app, error) && has(error, "player.android_test_only is not a boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "android_test_only", j::Value(), error) && settings.find("player")->find("android_test_only") == nullptr);
    JAGE_CHECK(has(manifest(true), "android:testOnly=\"true\""));
}

// Acceptance: player.android_former_activity adds an alias of the activity under the class name it gives, and a new project has none.
JAGE_TEST(android, the_former_activity_is_an_alias_only_when_the_project_asks_for_it) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    const auto manifest = [&] {
        return b::read_app_settings(settings, "Game", app, error) && a::read_apk_settings(settings, app, 0, false, apk, error) ? a::manifest_xml(apk) : std::string("unreadable");
    };
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "android_former_activity") != fields.end());
    JAGE_CHECK(has(manifest(), "<activity ") && !has(manifest(), "activity-alias"));
    JAGE_CHECK(b::app_settings_json(app).find("android_former_activity") == nullptr);
    JAGE_CHECK(b::set_app_setting(settings, "android_former_activity", j::Value("com.example.old.GameActivity"), error) && has(manifest(), "<activity-alias android:name=\"com.example.old.GameActivity\""));
    JAGE_CHECK(b::app_settings_json(app).find("android_former_activity") != nullptr);
    JAGE_CHECK(!b::set_app_setting(settings, "android_former_activity", j::Value(true), error) && has(error, "string") && has(manifest(), "activity-alias"));
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"android_former_activity":1}})"), "Game", app, error) && has(error, "player.android_former_activity"));
    JAGE_CHECK(b::set_app_setting(settings, "android_former_activity", j::Value(), error) && !has(manifest(), "activity-alias"));
    for (const char* bad : {"Activity", "com.example.1x", "io.jage.shell.Other"}) {
        JAGE_CHECK(b::set_app_setting(settings, "android_former_activity", j::Value(bad), error) && manifest() == "unreadable" && has(error, "player.android_former_activity"));
    }
}

// Acceptance: player.android_fullscreen, true by default, hides both system bars with transient bars on a swipe, re-applied on focus and resume,
// draws into the cutout and keeps the back gesture off the edges, and its opt-out leaves all of it to the system; the insets reach the native side either way.
JAGE_TEST(android, android_fullscreen_hides_the_bars_by_default_and_its_opt_out_keeps_them) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    a::ApkSettings apk;
    std::string error;
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.android_fullscreen && b::app_settings_json(app).find("android_fullscreen")->as_bool());
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && apk.fullscreen);
    const char* const full[] = {"window.setDecorFitsSystemWindows(false);", "bars.setSystemBarsBehavior(android.view.WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);",
                                "bars.hide(android.view.WindowInsets.Type.systemBars());", "android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY", "android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION",
                                "attributes.layoutInDisplayCutoutMode = android.view.WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;",
                                "public void onWindowFocusChanged(boolean focused) {\n        super.onWindowFocusChanged(focused);\n        if (focused) jageHideBars();",
                                "protected void onResume() {\n        super.onResume();\n        jageHideBars();"};
    const char* const insets[] = {"private native void jageInsets(int left, int top, int right, int bottom, int rotation, boolean wide);", "private volatile boolean jageInsetsReady;", "public void jageInsetsAgain() {",
                                  "getWindow().getDecorView().setOnApplyWindowInsetsListener(", "android.view.WindowInsets.Type.systemBars() | android.view.WindowInsets.Type.displayCutout()",
                                  "cutout.getSafeInsetTop()"};
    const std::string shown = a::shell_sources(apk)[0].text;
    for (const char* token : full) JAGE_CHECK(has(shown, token));
    for (const char* token : insets) JAGE_CHECK(has(shown, token));
    JAGE_CHECK(has(a::theme_xml(apk), "parent=\"@android:style/Theme.DeviceDefault.NoActionBar.Fullscreen\""));
    apk.kiosk = true;
    const std::string kiosk = a::shell_sources(apk)[0].text;
    JAGE_CHECK(has(kiosk, "super.onResume();\n        jageHideBars();\n        jageLockTask();\n    }"));
    // the back gesture's edges: the whole window excluded from API 29, re-applied at each layout, only with full screen
    const char* const edges[] = {"if (android.os.Build.VERSION.SDK_INT >= 29) {\n            getWindow().getDecorView().addOnLayoutChangeListener(",
                                 "view.setSystemGestureExclusionRects(java.util.Collections.singletonList(new android.graphics.Rect(0, 0, right - left, bottom - top)));"};
    for (const char* token : edges) JAGE_CHECK(has(kiosk, token));
    apk.edge_touches = false;
    for (const char* token : edges) JAGE_CHECK(!has(a::shell_sources(apk)[0].text, token));
    JAGE_CHECK(b::set_app_setting(settings, "android_edge_touches", j::Value(false), error) && b::read_app_settings(settings, "Game", app, error) && !app.android_edge_touches &&
               a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.edge_touches && !b::app_settings_json(app).find("android_edge_touches")->as_bool());
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"android_edge_touches":"no"}})"), "Game", app, error) && has(error, "player.android_edge_touches is not a boolean"));
    JAGE_CHECK(b::set_app_setting(settings, "android_edge_touches", j::Value(), error) && b::read_app_settings(settings, "Game", app, error) && app.android_edge_touches);
    JAGE_CHECK(b::set_app_setting(settings, "android_fullscreen", j::Value(false), error) && b::read_app_settings(settings, "Game", app, error) && !app.android_fullscreen);
    JAGE_CHECK(a::read_apk_settings(settings, app, 0, false, apk, error) && !apk.fullscreen);
    const std::string bars = a::shell_sources(apk)[0].text;
    for (const char* token : full) JAGE_CHECK(!has(bars, token));
    JAGE_CHECK(app.android_edge_touches && !has(bars, "setSystemGestureExclusionRects"));
    JAGE_CHECK(!has(bars, "jageHideBars") && !has(bars, "onWindowFocusChanged"));
    for (const char* token : insets) JAGE_CHECK(has(bars, token));
    JAGE_CHECK(has(a::theme_xml(apk), "parent=\"@android:style/Theme.DeviceDefault.NoActionBar\""));
    JAGE_CHECK(!b::set_app_setting(settings, "android_fullscreen", j::Value("no"), error) && has(error, "boolean"));
    JAGE_CHECK(!b::read_app_settings(parse(R"({"player":{"android_fullscreen":0}})"), "Game", app, error) && has(error, "player.android_fullscreen is not a boolean"));
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "android_fullscreen") != fields.end());
}

// Acceptance: every shell sends the display's rotation with the insets, again at each display change (a turn by 180 degrees) and configuration change.
JAGE_TEST(android, every_shell_sends_the_display_rotation_with_its_insets_on_each_display_and_configuration_change) {
    const char* const rotation[] = {"private native void jageInsets(int left, int top, int right, int bottom, int rotation, boolean wide);",
                                    "registerDisplayListener(jageRotation, null);", "unregisterDisplayListener(jageRotation);",
                                    "public void onDisplayChanged(int display) {\n            jageInsetsSend();",
                                    "super.onConfigurationChanged(configuration);\n        jageInsetsSend();",
                                    "getWindow().getDecorView().getDisplay();", "display.getRealMetrics(metrics);",
                                    "display.getRotation(), metrics.widthPixels > metrics.heightPixels);"};
    a::ApkSettings s;
    for (const bool kiosk : {false, true}) {
        for (const bool ar : {false, true}) {
            s.kiosk = kiosk;
            s.ar = ar ? "required" : "";
            s.fullscreen = !ar;
            const std::string shell = a::shell_sources(s)[0].text;
            for (const char* token : rotation) JAGE_CHECK(has(shell, token));
        }
    }
}

JAGE_TEST(android, kiosk_java_guards_policy_and_boot_and_preserves_the_ordinary_shell) {
    a::ApkSettings s;
    s.fullscreen = false;
    const auto ordinary = a::shell_sources(s);
    JAGE_CHECK(ordinary.size() == 2 && ordinary[0].file == "JageActivity.java" && ordinary[1].file == "JageCallback.java");
    // the ordinary shell without full screen is the dialog member, Back's and the insets' members and nothing else
    const std::string& plain = ordinary[0].text;
    JAGE_CHECK(plain.starts_with("// The activity of every JAGE game on Android; jage build keeps a \"// @jage <features>\" block up to \"// @jage end\" only when the app has all its features (manual 28, \"The Java shell\").\npackage io.jage.shell;\n\npublic final class JageActivity extends android.app.NativeActivity {\n    private android.widget.TextView jageReader;"));
    JAGE_CHECK(plain.ends_with("        jageInsets(jageInsetsLast[0], jageInsetsLast[1], jageInsetsLast[2], jageInsetsLast[3], display.getRotation(), metrics.widthPixels > metrics.heightPixels);\n    }\n\n    @Override\n    protected void onResume() {\n        super.onResume();\n    }\n}\n") && !has(plain, "import "));
    s.kiosk = true;
    const auto sources = a::shell_sources(s);
    JAGE_CHECK(sources.size() == 4);
    if (sources.size() != 4) return;
    const std::string& activity = sources[0].text;
    JAGE_CHECK(sources[0].file == "JageActivity.java" && has(activity, "extends android.app.NativeActivity"));
    JAGE_CHECK(has(activity, "protected void onResume()") && has(activity, "super.onResume();"));
    JAGE_CHECK(has(activity, "if (!policy.isDeviceOwnerApp(getPackageName())) {") && has(activity, "private static boolean nonOwnerLogged;"));
    JAGE_CHECK(has(activity, "if (!nonOwnerLogged) {") && has(activity, "Log.i(\"jage\", \"Kiosk: app is not device owner; starting normally\");") && has(activity, "nonOwnerLogged = true;"));
    const auto guard = activity.find("return;", activity.find("if (!policy.isDeviceOwnerApp(getPackageName()))")), allow = activity.find("policy.setLockTaskPackages(admin, new String[] {getPackageName()});"), lock = activity.find("startLockTask();");
    JAGE_CHECK(guard != std::string::npos && allow != std::string::npos && lock != std::string::npos && guard < allow && allow < lock);
    JAGE_CHECK(has(activity, "new ComponentName(this, JageDeviceAdminReceiver.class)") && has(activity, "ActivityManager.LOCK_TASK_MODE_LOCKED"));
    JAGE_CHECK(has(activity, "Intent.ACTION_MAIN") && has(activity, "Intent.CATEGORY_HOME") && has(activity, "Intent.CATEGORY_DEFAULT") && has(activity, "policy.addPersistentPreferredActivity(admin, home, new ComponentName(this, JageActivity.class));"));
    JAGE_CHECK(sources[2].file == "JageDeviceAdminReceiver.java" && has(sources[2].text, "extends android.app.admin.DeviceAdminReceiver"));
    const std::string& boot = sources[3].text;
    JAGE_CHECK(sources[3].file == "JageBootReceiver.java" && has(boot, "extends BroadcastReceiver"));
    JAGE_CHECK(has(boot, "if (!Intent.ACTION_BOOT_COMPLETED.equals(intent.getAction()))") && has(boot, "if (!policy.isDeviceOwnerApp(context.getPackageName()))"));
    JAGE_CHECK(boot.find("isDeviceOwnerApp") < boot.find("new Intent(context, JageActivity.class)") && has(boot, "Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP") && has(boot, "context.startActivity(launch);"));
    JAGE_CHECK(!has(activity, "onTouchEvent") && !has(activity, "onKeyDown") && !has(boot, "LOCKED_BOOT_COMPLETED"));
    s.kiosk = false;
    JAGE_CHECK(a::shell_sources(s)[0].text == ordinary[0].text);
}

// Acceptance: one shell template serves kiosk and AR alone and together; each combination's activity source and manifest are pinned,
// and an app without a feature carries none of its tokens (classes.dex is compiled from this text, so it holds none either).
JAGE_TEST(android, one_shell_template_serves_kiosk_and_ar_alone_and_together) {
    struct Combination {
        bool kiosk, ar;
        const char* sha256;
    };
    const std::array<Combination, 4> combinations = {{
        {false, false, "51a76dbc13748abe145160df5929a68a1f22bb0ba808b0e61f9738793540b1ad"},
        {false, true, "685808837e902779376841884d4530304ddabb14eb75c1d152a1cbb7889aa0ad"},
        {true, false, "312e6e4789f3e2ee69ffa0ad9e672e8f3ccf36df42bf68b3c7c53ac1bf23309f"},
        {true, true, "5a96c3c8328040cf22644cc4d8c34970578806ea2bae5f4b55f4d6b8dd9a991a"},
    }};
    const std::array<const char*, 6> kiosk_tokens = {"DevicePolicyManager", "startLockTask", "JageDeviceAdminReceiver", "CATEGORY_HOME", "Kiosk:", "setLockTaskPackages"};
    const std::array<const char*, 12> ar_tokens = {"jagePermission", "jageDisplay", "requestPermissions", "onRequestPermissionsResult", "PackageManager", "import android.graphics.Rect;",
                                                   "import android.os.Build;", "import android.graphics.Point;", "import android.view.Display;",
                                                   "Build.VERSION.SDK_INT < 30", "getDefaultDisplay()", "getRealSize(size)"};
    const std::array<const char*, 5> ar_manifest = {"android.permission.CAMERA", "com.google.ar.core", "<queries>", "InstallActivity", "android.hardware.camera.ar"};
    for (const Combination& c : combinations) {
        a::ApkSettings s;
        s.package = "com.example.game";
        s.kiosk = c.kiosk;
        s.ar = c.ar ? "required" : "";
        s.arcore_min_apk_version = "262070000";
        const auto sources = a::shell_sources(s);
        JAGE_CHECK(sources.size() == (c.kiosk ? 4u : 2u) && !sources.empty() && sources[0].file == "JageActivity.java");
        if (sources.empty()) continue;
        const std::string& activity = sources[0].text;
        const std::string sha = jage::core::sha256(activity).hex();
        if (sha != c.sha256) std::printf("    kiosk %d ar %d: sha256 %s\n", c.kiosk, c.ar, sha.c_str());
        JAGE_CHECK(sha == c.sha256);
        JAGE_CHECK(has(activity, "public void jageAnnounce(final String text)") && has(activity, "!manager.isEnabled()") &&
                   has(activity, "setAccessibilityLiveRegion(android.view.View.ACCESSIBILITY_LIVE_REGION_POLITE)") &&
                   has(activity, "jageReader.setText(text)"));
        JAGE_CHECK(!has(activity, "@jage ") || activity.starts_with("// The activity"));
        // every shell, the ordinary one too, carries the dialog a device without a graphics class shows (manual 04, "The Java shell")
        JAGE_CHECK(has(activity, "public void jageMessageBox(final String title, final String text)") && has(activity, "new android.app.AlertDialog.Builder(JageActivity.this)") &&
                   has(activity, ".setPositiveButton(android.R.string.ok, null)") && has(activity, "jageBoxOpen = false;") &&
                   has(activity, "public boolean jageMessageBoxOpen()") && has(activity, "runOnUiThread"));
        // and Back (manual 04, "Back"): the callback from API 33 hands it to the native side, which calls back for the default
        JAGE_CHECK(has(activity, "if (android.os.Build.VERSION.SDK_INT >= 33) {") &&
                   has(activity, "getOnBackInvokedDispatcher().registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, new android.window.OnBackInvokedCallback() {") &&
                   has(activity, "if (jageBackReady) jageBack();\n                    else onBackPressed();") && has(activity, "private native void jageBack();") &&
                   has(activity, "private volatile boolean jageBackReady;") && has(activity, "public void jageBackDefault() {"));
        // and touch unbatched from API 30: the framework's resampling moves a lift onto the last resampled move (manual 04, "Touch")
        JAGE_CHECK(has(activity, "public void onAttachedToWindow() {\n        super.onAttachedToWindow();\n        if (android.os.Build.VERSION.SDK_INT >= 30) "
                                 "getWindow().getDecorView().requestUnbufferedDispatch(android.view.InputDevice.SOURCE_CLASS_POINTER);\n    }"));
        for (const char* token : kiosk_tokens) JAGE_CHECK(has(activity, token) == c.kiosk);
        for (const char* token : ar_tokens) JAGE_CHECK(has(activity, token) == c.ar);
        JAGE_CHECK(has(activity, "setPermissionGrantState") == (c.kiosk && c.ar) && has(activity, "canAdminGrantSensorsPermissions") == (c.kiosk && c.ar));
        const std::string m = a::manifest_xml(s);
        JAGE_CHECK(!has(m, "activity-alias"));
        // the setting for an app shipped before: its old activity name with the library's name, in a kiosk as HOME, and one icon
        s.former_activity = "com.example.old.GameActivity";
        const std::string updated = a::manifest_xml(s);
        const std::size_t alias_at = updated.find("        <activity-alias android:name=\"com.example.old.GameActivity\" android:targetActivity=\"io.jage.shell.JageActivity\" android:exported=\"true\">");
        const std::string_view alias_end = "</activity-alias>\n";
        const std::size_t end_at = updated.find(alias_end);
        JAGE_CHECK(alias_at != std::string::npos && end_at != std::string::npos && alias_at > updated.find("</activity>"));
        if (alias_at != std::string::npos && end_at != std::string::npos) {
            const std::string alias = updated.substr(alias_at, end_at + alias_end.size() - alias_at);
            JAGE_CHECK(has(alias, "android.app.lib_name") && has(alias, "category.HOME") == c.kiosk && !has(alias, "LAUNCHER"));
            JAGE_CHECK(std::string(updated).erase(alias_at, alias.size()) == m);
        }
        for (const char* token : ar_manifest) JAGE_CHECK(has(m, token) == c.ar);
        for (const char* token : {"JageDeviceAdminReceiver", "JageBootReceiver", "RECEIVE_BOOT_COMPLETED", "category.HOME"}) JAGE_CHECK(has(m, token) == c.kiosk);
        if (c.kiosk && c.ar) JAGE_CHECK(m.find("</activity>") < m.find("JageDeviceAdminReceiver") && m.find("JageBootReceiver") < m.find("com.google.ar.core.InstallActivity") && m.find("android.permission.CAMERA") < m.find("<application "));
    }
    std::string out, error;
    JAGE_CHECK(a::shell_blocks("a\n  // @jage ar\nb\n  // @jage kiosk\nc\n  // @jage end\n// @jage end\nd\n", false, true, false, false, false, false, out, error) && out == "a\nb\nd\n");
    JAGE_CHECK(!a::shell_blocks("a\n// @jage ar\nb\n", false, true, false, false, false, false, out, error) && has(error, "without its end"));
    JAGE_CHECK(!a::shell_blocks("// @jage end\n", true, true, true, true, true, true, out, error) && has(error, "line 1") && has(error, "without a block"));
    JAGE_CHECK(!a::shell_blocks("// @jage vr\n// @jage end\n", true, true, true, true, true, true, out, error) && has(error, "names vr, not kiosk, ar, screen, permission, fullscreen or edges"));
    // When the Android SDK and JDK are installed, compile and dex the AR-without-kiosk shell and JageCallback at the minimum API.
    a::Tools tools;
    std::string missing;
    if (a::find_tools("", "", "", tools, missing)) {
        const jage::test::TempDir tmp("android-shell-ar-compile", false);
        const std::string java_dir = p::join(tmp.path(), "java/io/jage/shell");
        const std::string classes = p::join(tmp.path(), "classes"), dex_dir = p::join(tmp.path(), "dex");
        JAGE_CHECK(p::create_directories(java_dir) && p::create_directories(classes) && p::create_directories(dex_dir));
        a::ApkSettings ar_only;
        ar_only.package = "com.example.aronly";
        ar_only.ar = "required";
        const auto sources = a::shell_sources(ar_only);
        JAGE_CHECK(sources.size() == 2 && sources[0].file == "JageActivity.java" && sources[1].file == "JageCallback.java");
        const std::array<std::string_view, 9> javac_args = {"--release", "11", "-encoding", "UTF-8", "-implicit:none", "-classpath", tools.android_jar, "-d", classes};
        std::vector<std::string_view> javac_cmd(javac_args.begin(), javac_args.end());
        std::vector<std::string> src_paths;
        for (const auto& source : sources) {
            src_paths.push_back(p::join(java_dir, source.file));
            JAGE_CHECK(p::write_text(src_paths.back(), source.text));
        }
        for (const std::string& path : src_paths) javac_cmd.push_back(path);
        p::ProcessResult jc;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.javac, javac_cmd, jc) && jc.exit_code == 0);
        const std::string min_api = std::to_string(a::kMinSdk);
        const std::string class_dir = p::join(classes, "io/jage/shell");
        std::vector<p::FileInfo> class_entries;
        JAGE_CHECK(p::list_directory(class_dir, class_entries) && !class_entries.empty());
        std::vector<std::string> class_files;
        for (const p::FileInfo& e : class_entries) if (e.name.ends_with(".class")) class_files.push_back(p::join(class_dir, e.name));
        std::vector<std::string_view> d8_cmd = {"-cp", tools.d8_jar, "com.android.tools.r8.D8", "--release", "--min-api", min_api, "--lib", tools.android_jar, "--output", dex_dir};
        for (const std::string& file : class_files) d8_cmd.push_back(file);
        p::ProcessResult d8;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, tools.java, d8_cmd, d8) && d8.exit_code == 0 && p::exists(p::join(dex_dir, "classes.dex")));
    }
}

// Acceptance: an AR app's manifest carries ARCore's entries (the camera, the AR feature when required, the AAR's queries, the meta-data with
// its min_apk_version, its install activity), an app without player.android_ar none of them; app.set takes android_ar and refuses another value.
JAGE_TEST(android, an_ar_app_carries_arcores_manifest_entries) {
    j::Value settings = parse("{}");
    std::string error;
    b::AppSettings app;
    a::ApkSettings s;
    JAGE_CHECK(b::read_app_settings(settings, "x", app, error) && app.android_ar.empty() && a::read_apk_settings(settings, app, 1, false, s, error));
    JAGE_CHECK(!has(a::manifest_xml(s), "CAMERA") && !has(a::manifest_xml(s), "com.google.ar.core") && !has(a::manifest_xml(s), "<queries>"));
    JAGE_CHECK(b::set_app_setting(settings, "android_ar", j::Value("required"), error) && b::read_app_settings(settings, "x", app, error) && app.android_ar == "required");
    JAGE_CHECK(a::read_apk_settings(settings, app, 1, false, s, error) && s.ar == "required");
    s.arcore_min_apk_version = "262070000";
    const std::string m = a::manifest_xml(s);
    const std::size_t application = m.find("<application ");
    JAGE_CHECK(has(m, "<uses-permission android:name=\"android.permission.CAMERA\"/>") && m.find("android.permission.CAMERA") < application);
    JAGE_CHECK(has(m, "<uses-feature android:name=\"android.hardware.camera.ar\"/>") && m.find("<queries>") < application);
    JAGE_CHECK(has(m, "<package android:name=\"com.google.ar.core\"/>") && has(m, "<package android:name=\"com.android.vending\"/>") && has(m, "com.google.android.play.core.install.BIND_INSTALL_SERVICE"));
    JAGE_CHECK(has(m, "<meta-data android:name=\"com.google.ar.core\" android:value=\"required\"/>") && has(m, "<meta-data android:name=\"com.google.ar.core.min_apk_version\" android:value=\"262070000\"/>"));
    JAGE_CHECK(has(m, "<activity android:name=\"com.google.ar.core.InstallActivity\"") && has(m, "android:exported=\"false\" android:launchMode=\"singleTop\""));
    JAGE_CHECK(m.find("com.google.ar.core.InstallActivity") > m.find("</activity>") && m.find("com.google.ar.core.InstallActivity") < m.find("</application>"));
    JAGE_CHECK(b::set_app_setting(settings, "android_ar", j::Value("optional"), error) && b::read_app_settings(settings, "x", app, error) && a::read_apk_settings(settings, app, 1, false, s, error));
    JAGE_CHECK(has(a::manifest_xml(s), "android:value=\"optional\"") && !has(a::manifest_xml(s), "android.hardware.camera.ar") && has(a::manifest_xml(s), "android.permission.CAMERA"));
    JAGE_CHECK(b::app_settings_json(app).find("android_ar")->as_string() == "optional");
    JAGE_CHECK(!b::set_app_setting(settings, "android_ar", j::Value("sometimes"), error) && has(error, "neither required nor optional"));
}

namespace {

// A 64-bit AArch64 shared object: one LOAD segment (offset 0, address 0, 0x10000 bytes in memory, `align`) and a RELRO segment inside it
// ending at `relro_end`; `file` bytes long, the LOAD's file size all of them.
struct Elf {
    std::uint16_t machine = 183;
    std::uint64_t align = 0x4000, relro_end = 0x8000, load_offset = 0, load_vaddr = 0, load_memsz = 0x10000, relro_vaddr = 0x4000;
    std::uint32_t first_type = 1;  // the LOAD's type: 3 makes it a PT_INTERP, 6 a PT_PHDR
    std::size_t file = 64 + 2 * 56;
    std::int64_t filesz = -1;      // the LOAD's file size, -1 the file's
};
std::vector<std::uint8_t> elf(const Elf& e) {
    std::vector<std::uint8_t> b(e.file, 0);
    const auto put = [&](std::size_t at, std::uint64_t v, int bytes) { for (int i = 0; i < bytes; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    b[0] = 0x7F;
    b[1] = 'E';
    b[2] = 'L';
    b[3] = 'F';
    b[4] = 2;
    b[5] = 1;
    put(16, 3, 2);
    put(18, e.machine, 2);
    put(32, 64, 8);
    put(54, 56, 2);
    put(56, 2, 2);
    put(64, e.first_type, 4);
    put(64 + 8, e.load_offset, 8);
    put(64 + 16, e.load_vaddr, 8);
    put(64 + 32, e.filesz < 0 ? e.file : static_cast<std::uint64_t>(e.filesz), 8);
    put(64 + 40, e.load_memsz, 8);
    put(64 + 48, e.align, 8);
    put(120, 0x6474E552u, 4);
    put(120 + 16, e.relro_vaddr, 8);
    put(120 + 40, e.relro_end - e.relro_vaddr, 8);
    return b;
}
std::vector<std::uint8_t> elf(std::uint16_t machine, std::uint64_t align, std::uint64_t relro_end = 0x8000) {
    Elf e;
    e.machine = machine;
    e.align = align;
    e.relro_end = relro_end;
    return elf(e);
}

// A 32-bit ARM shared object: one LOAD segment (align 4 KiB) and one RELRO segment inside it.
struct Elf32 {
    std::uint16_t machine = 40;
    std::uint32_t align = 0x1000, relro_end = 0x2000, load_offset = 0, load_vaddr = 0, load_memsz = 0x4000, relro_vaddr = 0x1000;
    std::uint32_t first_type = 1;
    std::size_t file = 52 + 2 * 32;
};
std::vector<std::uint8_t> elf32(const Elf32& e = {}) {
    std::vector<std::uint8_t> b(e.file, 0);
    const auto put = [&](std::size_t at, std::uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) b[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i)); };
    b[0] = 0x7F;
    b[1] = 'E';
    b[2] = 'L';
    b[3] = 'F';
    b[4] = 1;
    b[5] = 1;
    put(16, 3, 2);
    put(18, e.machine, 2);
    put(28, 52, 4);
    put(42, 32, 2);
    put(44, 2, 2);
    put(52, e.first_type, 4);
    put(52 + 4, e.load_offset, 4);
    put(52 + 8, e.load_vaddr, 4);
    put(52 + 16, static_cast<std::uint32_t>(e.file), 4);
    put(52 + 20, e.load_memsz, 4);
    put(52 + 28, e.align, 4);
    put(84, 0x6474E552u, 4);
    put(84 + 8, e.relro_vaddr, 4);
    put(84 + 20, e.relro_end - e.relro_vaddr, 4);
    return b;
}

}  // namespace

// Acceptance: player.native_libraries names arm64-v8a and armeabi-v7a libraries inside the project; another ABI, a path outside it, a missing file
// and a library of another machine, page size or kind are refused with the reason before anything is written.
JAGE_TEST(android, a_native_library_of_another_abi_or_page_size_is_refused) {
    const jage::test::TempDir root_tmp_1("native-libraries", false);
    const std::string& root = root_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(root, "native")) && p::write_text(p::join(root, "native/libplugin.so"), "x"));
    std::vector<std::string> libs;
    std::string error;
    JAGE_CHECK(a::native_libraries(parse("{}"), root, libs, error) && libs.empty());
    JAGE_CHECK(a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["native/libplugin.so"]}}})"), root, libs, error) && libs.size() == 1 && libs[0] == p::join(root, "native/libplugin.so"));
    JAGE_CHECK(a::native_libraries(parse(R"({"player": {"native_libraries": {"armeabi-v7a": ["native/libplugin.so"]}}})"), root, "armeabi-v7a", libs, error) && libs.size() == 1 && libs[0] == p::join(root, "native/libplugin.so"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"x86_64": ["native/libplugin.so"]}}})"), root, libs, error) && has(error, "the ABI x86_64"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["../libplugin.so"]}}})"), root, libs, error) && has(error, "not a path inside the project"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["native/libnone.so"]}}})"), root, libs, error) && has(error, "no file of the project"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": ["native/libplugin.so"]}})"), root, libs, error) && has(error, "maps an ABI"));
    JAGE_CHECK(a::check_native_library(elf(183, 0x4000), "libplugin.so", error));
    JAGE_CHECK(a::check_native_library(elf32(), "libplugin.so", "armeabi-v7a", error));
    Elf32 bad_align;
    bad_align.align = 0x400;
    JAGE_CHECK(!a::check_native_library(elf32(bad_align), "libplugin.so", "armeabi-v7a", error) && has(error, "aligned to 1024 bytes, under the 4096") && has(error, "max-page-size=4096"));
    Elf32 bad_relro;
    bad_relro.relro_end = 0x1800;
    JAGE_CHECK(!a::check_native_library(elf32(bad_relro), "libplugin.so", "armeabi-v7a", error) && has(error, "RELRO") && has(error, "4 KiB"));
    Elf32 bad_machine;
    bad_machine.machine = 3;
    JAGE_CHECK(!a::check_native_library(elf32(bad_machine), "libplugin.so", "armeabi-v7a", error) && has(error, "built for x86, not 32-bit ARM (armeabi-v7a)"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "libplugin.so", "armeabi-v7a", error) && has(error, "32-bit little-endian"));
    JAGE_CHECK(!a::check_native_library(elf32(), "libplugin.so", "arm64-v8a", error) && has(error, "64-bit little-endian"));
    JAGE_CHECK(!a::check_native_library(elf32(), "libplugin.so", "x86_64", error) && has(error, "unknown Android ABI x86_64"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "plugin.so", error) && has(error, "lib<name>.so"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "libVkLayer_khronos_validation.so", error) && has(error, "packs itself"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "libVkLayer_overlay.so", error) && has(error, "named as a Vulkan layer"));
    JAGE_CHECK(!a::check_native_library(elf(62, 0x4000), "libplugin.so", error) && has(error, "built for x86-64 (x86_64), not AArch64 (arm64-v8a)"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x1000), "libplugin.so", error) && has(error, "aligned to 4096 bytes, under the 16384") && has(error, "max-page-size=16384"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000, 0x6000), "libplugin.so", error) && has(error, "RELRO"));
    std::vector<std::uint8_t> exe = elf(183, 0x4000);
    exe[16] = 2;
    JAGE_CHECK(!a::check_native_library(exe, "libplugin.so", error) && has(error, "not a shared object"));
    std::vector<std::uint8_t> narrow = elf(183, 0x4000);
    narrow[4] = 1;
    JAGE_CHECK(!a::check_native_library(narrow, "libplugin.so", error) && has(error, "64-bit little-endian"));
    std::vector<std::uint8_t> cut = elf(183, 0x4000);
    cut.resize(100);
    JAGE_CHECK(!a::check_native_library(cut, "libplugin.so", error) && has(error, "outside the file"));
    JAGE_CHECK(!a::check_native_library(std::vector<std::uint8_t>{'x'}, "libplugin.so", error) && has(error, "not an ELF library"));
    // the program headers as untrusted input, one broken rule each
    const auto refused = [&](const Elf& e, std::string_view why) { return !a::check_native_library(elf(e), "libplugin.so", error) && has(error, why); };
    Elf e;
    e.filesz = 0x100000;
    JAGE_CHECK(refused(e, "bytes lie outside the file"));
    e = {};
    e.load_offset = 0x100000;
    JAGE_CHECK(refused(e, "bytes lie outside the file"));
    e = {};
    e.load_memsz = 16;
    e.relro_end = 0x4000 + 8;
    JAGE_CHECK(refused(e, "larger in the file than in memory"));
    e = {};
    e.align = 24576;
    e.load_offset = 0x1000;
    e.load_vaddr = 0x7000;
    e.file = 0x2000;
    e.filesz = 0x100;
    JAGE_CHECK(refused(e, "24576 bytes, which is no power of two"));
    e = {};
    e.load_offset = 0x1000;
    e.file = 0x2000;
    e.filesz = 0x100;
    JAGE_CHECK(refused(e, "differ modulo its alignment"));
    e = {};
    e.load_vaddr = 0xFFFFFFFFFFFFC000u;
    JAGE_CHECK(refused(e, "past the end of the address space"));
    e = {};
    e.relro_vaddr = 0xFFFFFFFFFFFFF000u;
    e.relro_end = 0x10;
    JAGE_CHECK(refused(e, "RELRO segment that runs past the end of the address space"));
    e = {};
    e.first_type = 3;
    JAGE_CHECK(refused(e, "PT_INTERP"));
    e = {};
    e.first_type = 6;
    JAGE_CHECK(refused(e, "has no LOAD segment"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "libJageGame.so", error) && has(error, "packs itself"));
    JAGE_CHECK(!a::check_native_library(elf(183, 0x4000), "libarcore_sdk_c.so", error) && has(error, "packs itself"));
}

// Acceptance: a library reached through a link inside the project is refused, whether the link is the file or a folder on its path.
JAGE_TEST(android, a_native_library_through_a_link_is_refused) {
    const jage::test::TempDir root_tmp_2("native-library-links", false);
    const std::string& root = root_tmp_2.path();
    const jage::test::TempDir outside_tmp_3("native-library-outside", false);
    const std::string& outside = outside_tmp_3.path();
    JAGE_CHECK(p::create_directories(p::join(root, "native")) && p::create_directories(outside) && p::write_text(p::join(outside, "libplugin.so"), "x"));
    std::string error;
    std::vector<std::string> libs;
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(p::join(outside, "libplugin.so").c_str(), p::join(root, "native/libplugin.so").c_str()) == 0 && ::symlink(outside.c_str(), p::join(root, "linked").c_str()) == 0);
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["native/libplugin.so"]}}})"), root, libs, error) && has(error, "passes through a link"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["linked/libplugin.so"]}}})"), root, libs, error) && has(error, "passes through a link"));
    JAGE_CHECK(::unlink(p::join(root, "native/libplugin.so").c_str()) == 0 && ::unlink(p::join(root, "linked").c_str()) == 0);
#endif
    JAGE_CHECK(p::write_text(p::join(root, "native/libplugin.so"), "x"));
    JAGE_CHECK(!a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["native/libplugin.so", "native/libplugin.so"]}}})"), root, libs, error) && has(error, "twice"));
    JAGE_CHECK(a::native_libraries(parse(R"({"player": {"native_libraries": {"arm64-v8a": ["native/libplugin.so"]}}})"), root, libs, error) && libs.size() == 1);
}

// A C# game's library is packed only with Android's own cryptography: OpenSSL's shim ends the process on its first use, as does a library nothing starts.
JAGE_TEST(android, a_game_library_with_the_openssl_shim_or_without_jni_onload_is_refused) {
    const jage::test::TempDir tmp("game-library-crypto");
    const std::string lib = p::join(tmp.path(), "JageGame.so");
    const std::string exported = std::string("\x7f" "ELF") + '\0' + "jage_game_entry" + '\0' + "JNI_OnLoad" + '\0' + "java/security/MessageDigest";
    std::string error;
    JAGE_CHECK(p::write_text(lib, exported) && a::check_game_library(lib, error));
    JAGE_CHECK(p::write_text(lib, exported + '\0' + "No usable version of libssl was found") && !a::check_game_library(lib, error));
    JAGE_CHECK(has(error, "OpenSSL shim") && has(error, "Android has no libssl") && has(error, "android-arm64 or android-arm"));
    JAGE_CHECK(p::write_text(lib, std::string("\x7f" "ELF") + '\0' + "jage_game_entry" + '\0' + "MyJNI_OnLoad" + '\0') && !a::check_game_library(lib, error) && has(error, "exports no JNI_OnLoad"));
    JAGE_CHECK(!a::check_game_library(p::join(tmp.path(), "none.so"), error));
    const std::string refusal = a::bionic_rid_refusal("linux-bionic-arm64", "player/runtimes/android-arm64-v8a");
    JAGE_CHECK(has(refusal, "player/runtimes/android-arm64-v8a compiles C# for linux-bionic-arm64") && has(refusal, "Android has no libssl") && has(refusal, "android-arm64 and android-arm"));
}

// The index the build writes is what the platform layer's reader of the APK takes: every file, its folders, nothing else.
JAGE_TEST(android, the_asset_index_reads_back_through_the_platform_layer) {
    const std::string text = a::asset_index({"packs/base.jagepack", "manifest.json", "shaders/lib/a.slang", "manifest.json", "jage-assets.idx"});
    JAGE_CHECK(text == "jage-assets.idx\nmanifest.json\npacks/base.jagepack\nshaders/lib/a.slang\n");
    jage::platform::android::AssetIndex index;
    std::string error;
    JAGE_CHECK(index.parse(text, error) && index.size() == 4);
    JAGE_CHECK(index.has_file("packs/base.jagepack") && index.has_file("jage-assets.idx") && index.has_directory("shaders/lib") && index.has_directory("") && !index.has_file("shaders"));
    std::vector<p::FileInfo> top;
    JAGE_CHECK(index.list("", top) && top.size() == 4 && top[0].name == "jage-assets.idx" && top[1].name == "manifest.json" && top[2].name == "packs" && top[2].directory && top[3].name == "shaders");
}

// The zip: the fixed entry order, the DOS date 1981-01-01 in every header, libraries, packs and resources.arsc stored, the rest deflated.
JAGE_TEST(android, the_zip_has_a_fixed_order_and_date_and_stores_the_libraries) {
    std::vector<std::string> names = {"assets/packs/base.jagepack", "lib/arm64-v8a/libjage_player.so", "assets/manifest.json", "res/mipmap-mdpi/ic_launcher.png", "resources.arsc", "classes.dex", "AndroidManifest.xml"};
    std::sort(names.begin(), names.end(), [](const std::string& x, const std::string& y) { return a::apk_entry_before(x, y); });
    JAGE_CHECK(names == std::vector<std::string>({"AndroidManifest.xml", "classes.dex", "resources.arsc", "res/mipmap-mdpi/ic_launcher.png", "lib/arm64-v8a/libjage_player.so", "assets/manifest.json", "assets/packs/base.jagepack"}));
    std::vector<a::ZipEntry> entries;
    const std::string text(4000, 'x');
    for (const std::string& n : names) entries.push_back(a::ZipEntry{n, std::vector<std::uint8_t>(text.begin(), text.end()), !a::stored_entry(n)});
    std::vector<std::uint8_t> zip, again;
    std::string error;
    JAGE_CHECK(a::write_zip(entries, zip, error) && a::write_zip(entries, again, error) && zip == again);
    std::size_t at = 0;
    for (const a::ZipEntry& e : entries) {
        JAGE_CHECK(at + 30 <= zip.size() && le32(zip, at) == 0x04034b50u);
        if (at + 30 > zip.size()) return;
        const std::uint32_t method = le16(zip, at + 8), csize = le32(zip, at + 18), nlen = le16(zip, at + 26);
        JAGE_CHECK(le16(zip, at + 10) == 0 && le16(zip, at + 12) == 0x0221u && le16(zip, at + 28) == 0 && std::string(zip.begin() + static_cast<std::ptrdiff_t>(at + 30), zip.begin() + static_cast<std::ptrdiff_t>(at + 30 + nlen)) == e.name);
        JAGE_CHECK(method == (e.deflate ? 8u : 0u));
        if (method == 8) {
            std::vector<std::uint8_t> back;
            const std::span<const std::uint8_t> body(zip.data() + at + 30 + nlen, csize);
            JAGE_CHECK(jage::assets::inflate(body, back, error) && back == e.data && csize < e.data.size());
        }
        at += 30 + nlen + csize;
    }
    JAGE_CHECK(le32(zip, at) == 0x02014b50u && le32(zip, zip.size() - 22) == 0x06054b50u && le16(zip, zip.size() - 12) == entries.size());
    JAGE_CHECK(a::stored_entry("lib/arm64-v8a/libjage_player.so") && a::stored_entry("resources.arsc") && a::stored_entry("assets/packs/base.jagepack") && !a::stored_entry("classes.dex"));
}

// Acceptance: a loose .ogg is a stored entry, as every file aapt2's default noCompress list names, so AssetManager.openFd reads it; other files stay deflated and the zip stays the same bytes.
JAGE_TEST(android, loose_media_is_stored_like_aapt2s_default_no_compress_list) {
    JAGE_CHECK(a::stored_entry("kitbase/click.ogg") && a::stored_entry("assets/kitbase/click.ogg") && a::stored_entry("assets/music/Theme.MP3") && a::stored_entry("assets/photo.jpg") && a::stored_entry("assets/clip.webm"));
    JAGE_CHECK(!a::stored_entry("assets/data.json") && !a::stored_entry("assets/ogg") && !a::stored_entry("assets/notes.oggx") && !a::stored_entry("classes.dex"));
    const std::vector<std::uint8_t> body(4000, 'x');
    std::vector<a::ZipEntry> entries;
    for (const char* n : {"assets/data.json", "assets/kitbase/click.ogg"}) entries.push_back(a::ZipEntry{n, body, !a::stored_entry(n)});
    std::vector<std::uint8_t> zip, again;
    std::string error;
    JAGE_CHECK(a::write_zip(entries, zip, error) && a::write_zip(entries, again, error) && zip == again);
    const std::size_t json_size = 30 + le16(zip, 26) + le32(zip, 18);
    JAGE_CHECK(le16(zip, 8) == 8u && le32(zip, 18) < body.size());
    JAGE_CHECK(zip.size() > json_size + 30 && le16(zip, json_size + 8) == 0u && le32(zip, json_size + 18) == body.size());
}

// Without the SDK, its build-tools, its platform or a JDK the build stops before it writes anything and says how to install what is missing.
JAGE_TEST(android, a_missing_tool_is_named_with_how_to_provide_it) {
    const Fixture f = make_fixture("android-missing");
    std::string home, java;
    const bool had_home = p::get_env("ANDROID_HOME", home), had_java = p::get_env("JAVA_HOME", java);
    (void)p::unset_env("ANDROID_HOME");
    (void)p::unset_env("JAVA_HOME");
    b::BuildOptions o = android_options(f);
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "the Android SDK: set ANDROID_HOME") && has(error, "sdkmanager \"build-tools;36.0.0\" \"platforms;android-36\""));
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0");
    JAGE_CHECK(p::create_directories(sdk));
    o.exporter_options.emplace_back("sdk", sdk);
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "build-tools 36.0.0") && has(error, "sdkmanager \"build-tools;36.0.0\""));
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")));
    for (const char* t : {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"}) JAGE_CHECK(p::write_text(p::join(tools, b::host_platform() == "windows" && std::string(t).find('.') == std::string::npos ? std::string(t) + ".exe" : t), "stand-in"));
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "platform android-36") && has(error, "sdkmanager \"platforms;android-36\""));
    JAGE_CHECK(p::create_directories(p::join(sdk, "platforms/android-36")) && p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "a JDK 17 or newer") && has(error, "JAVA_HOME"));
    o.exporter_options.emplace_back("jdk", p::join(f.dir, "jdk"));
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "a JDK at") && has(error, "bin/java"));
    JAGE_CHECK(!p::exists(f.out));
    if (had_home) (void)p::set_env("ANDROID_HOME", home);
    if (had_java) (void)p::set_env("JAVA_HOME", java);
    (void)p::remove_directory(f.dir);
}

// A development APK packs the runtime's Khronos validation layer: a runtime without it is refused before anything is written.
JAGE_TEST(android, a_development_apk_needs_the_runtimes_validation_layer) {
    const Fixture f = make_fixture("android-validation");
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    for (const char* t : {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"}) JAGE_CHECK(p::write_text(p::join(tools, b::host_platform() == "windows" && std::string(t).find('.') == std::string::npos ? std::string(t) + ".exe" : t), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    for (const char* t : {"java", "javac", "keytool"}) JAGE_CHECK(p::write_text(p::join(jdk, std::string("bin/") + t + (b::host_platform() == "windows" ? ".exe" : "")), "stand-in"));
    b::BuildOptions o = android_options(f);
    o.exporter_options.emplace_back("sdk", sdk);
    o.exporter_options.emplace_back("jdk", jdk);
    o.development = true;
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "a development APK packs the Vulkan validation layer") && has(error, "vulkan-validation/libVkLayer_khronos_validation.so"));
    JAGE_CHECK(p::create_directories(p::join(f.runtime, "vulkan-validation")) && p::write_text(p::join(f.runtime, "vulkan-validation/libVkLayer_khronos_validation.so"), "stand-in layer"));
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "with its LICENSE.txt"));
    JAGE_CHECK(!p::exists(f.out));
    (void)p::remove_directory(f.dir);
}

// A product keystore signs only an APK whose player trusts a release key: one that trusts the development key would take any app's
// arguments, so the build is refused before anything is written, and --release, which gives the game its own key, passes the check.
JAGE_TEST(android, a_keystore_is_refused_for_a_build_without_a_release_key) {
    const Fixture f = make_fixture("android-keystore-trust");
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    for (const char* t : {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"}) JAGE_CHECK(p::write_text(p::join(tools, b::host_platform() == "windows" && std::string(t).find('.') == std::string::npos ? std::string(t) + ".exe" : t), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    for (const char* t : {"java", "javac", "keytool"}) JAGE_CHECK(p::write_text(p::join(jdk, std::string("bin/") + t + (b::host_platform() == "windows" ? ".exe" : "")), "stand-in"));
    const std::string keystore = p::join(f.dir, "test-product.p12"), password = p::join(f.dir, "test-password.txt");
    JAGE_CHECK(p::write_text(keystore, "stand-in keystore, test material") && p::write_text(password, "test\n") && p::set_owner_only(password));
    b::BuildOptions o = android_options(f);
    o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}, {"keystore", keystore}, {"keystore-pass-file", password}};
    b::BuildResult r;
    std::string error;
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "--keystore signs a product APK") && has(error, "add --release, which gives the game a key of its own") && !p::exists(f.out));
    {
        const package_fixture::EnvVar data("JAGE_USER_DATA_DIR", p::join(f.dir, "user")), ci("CI", "");
        o.release = true;
        JAGE_CHECK(!b::build_project(o, r, error) && !has(error, "--keystore signs a product APK"));
    }
    // a release-keyed runtime passes the check: any later refusal is another one
    b::SigningKey test_release;
    test_release.seed.fill(0x5e);
    const std::string release_key = test_release.public_hex();
    const a::Signing s{keystore, "", "", password};
    JAGE_CHECK(a::check_keystore_trust(s, true, error) && a::check_keystore_trust(a::Signing{}, false, error) && !a::check_keystore_trust(s, false, error));
    for (const auto& [dir, abi] : {std::pair{f.runtime, "arm64-v8a"}, std::pair{f.runtime32, "armeabi-v7a"}})
        JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), std::string(R"({"platform": "android", "abi": ")") + abi + R"(", "commit": ")" + jage::build::engine_commit_name() + R"(", "version": ")" + jage::build::engine_version_name() + R"(", "shaders": "precompiled", "graphics": "none", "manifest_key": ")" + release_key + "\"}"));
    o.release = false;
    for (std::size_t i = 0; i < 32; ++i) o.signing_key += "5e";
    o.out = p::join(f.dir, "out-stale");
    const std::string stamp = std::string("jage-manifest-key=") + '\0' + "jage-manifest-key=" + release_key + '\n';
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "manifest_key") && has(error, "arm64-v8a") && !p::exists(o.out));
    JAGE_CHECK(p::write_text(p::join(f.runtime, "libjage_player.so"), stamp));
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "manifest_key") && has(error, "armeabi-v7a") && !p::exists(o.out));
    JAGE_CHECK(p::write_text(p::join(f.runtime32, "libjage_player.so"), stamp));
    for (const auto& [dir, abi] : {std::pair{f.runtime, "arm64-v8a"}, std::pair{f.runtime32, "armeabi-v7a"}}) {
        const std::string framework = p::join(dir, "framework");
        const std::string player = p::join(framework, "libjage_player.so");
        JAGE_CHECK(p::create_directories(framework) && p::write_text(player, "jage-manifest-key=\n"));
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "manifest_key") && has(error, abi) && has(error, player) && !p::exists(o.out));
        JAGE_CHECK(p::write_text(player, stamp));
    }
    JAGE_CHECK(!b::build_project(o, r, error) && !has(error, "--keystore signs a product APK") && !has(error, "manifest_key"));
    (void)p::remove_directory(f.dir);
}

// A release key's password comes from a variable or a file; on the command line it is refused without being read.
JAGE_TEST(android, a_password_is_never_an_argument) {
    const jage::core::Command* cmd = jage::core::find_command("build");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view args[] = {"project", "--platform", "android", "--out", "out", "--keystore", "release.p12", "--keystore-pass", "hunter2"};
    JAGE_CHECK(cmd->fn(args) == 2);
    a::Signing s{"", "", "", ""};
    std::string error;
    JAGE_CHECK(a::check_signing(s, error));
    const Fixture f = make_fixture("android-signing");
    s.keystore = p::join(f.dir, "release.p12");
    JAGE_CHECK(p::write_text(s.keystore, "stand-in"));
    JAGE_CHECK(!a::check_signing(s, error) && has(error, "--keystore-pass-env") && has(error, "never from the command line"));
    s.password_env = "JAGE_TEST_UNSET_KEYSTORE_PASSWORD";
    JAGE_CHECK(!a::check_signing(s, error) && has(error, "is not set"));
    s.password_env.clear();
    s.password_file = p::join(f.dir, "password.txt");
    JAGE_CHECK(!a::check_signing(s, error) && p::write_text(s.password_file, "x\n"));
    if (b::host_platform() != "windows") JAGE_CHECK(!a::check_signing(s, error) && has(error, "can be read by other users"));
    JAGE_CHECK(p::set_owner_only(s.password_file) && a::check_signing(s, error));
    JAGE_CHECK(!a::check_signing(a::Signing{"", "alias", "", ""}, error) && has(error, "go with --keystore"));
    // the Android options belong to an Android build
    b::BuildOptions o = android_options(f);
    o.platform = "linux";
    o.runtimes.clear();
    o.runtime = f.runtime;
    o.exporter_options.emplace_back("keystore", s.keystore);
    b::BuildResult r;
    JAGE_CHECK(!b::build_project(o, r, error) && has(error, "add --platform android"));
    (void)p::remove_directory(f.dir);
}

namespace {

// A project with the kinds of Java parts the tablet game kit carries: sources in two folders, a jar, three manifest fragments and resources.
struct JavaProject {
    jage::test::TempDir dir{"android-java", true};
    std::string root = dir.path();
    JavaProject() {
        JAGE_CHECK(p::create_directories(p::join(root, "android/java/com/example/kit")) && p::create_directories(p::join(root, "android/more")) && p::create_directories(p::join(root, "android/res/xml")));
        JAGE_CHECK(p::write_text(p::join(root, "android/java/com/example/kit/Kiosk.java"), "// kiosk\npackage com.example.kit;\npublic final class Kiosk {}\n"));
        JAGE_CHECK(p::write_text(p::join(root, "android/java/com/example/kit/Admin.java"), "/* admin */ package com.example.kit ;\npublic final class Admin extends android.app.admin.DeviceAdminReceiver {}\n"));
        JAGE_CHECK(p::write_text(p::join(root, "android/java/README.txt"), "not a source\n") && p::write_text(p::join(root, "android/more/Extra.java"), "public final class Extra {}\n"));
        JAGE_CHECK(p::write_text(p::join(root, "android/libs.jar"), "PK") && p::write_text(p::join(root, "android/res/xml/kit_admin.xml"), "<device-admin/>\n"));
        JAGE_CHECK(p::write_text(p::join(root, "android/top.xml"), "    <uses-permission android:name=\"android.permission.INTERNET\"/>\n    <queries><intent><action android:name=\"${applicationId}.UPDATES\"/></intent></queries>"));
        JAGE_CHECK(p::write_text(p::join(root, "android/application.xml"), "        <receiver android:name=\"com.example.kit.Admin\" android:exported=\"true\"/>\n"));
        JAGE_CHECK(p::write_text(p::join(root, "android/activity.xml"), "            <property android:name=\"android.window.PROPERTY_COMPAT_ALLOW_RESTRICTED_RESIZABILITY\" android:value=\"true\"/>\n"));
    }
    std::string settings(std::string_view java) const { return std::string(R"({"player": {"android_java": )") + std::string(java) + "}}"; }
    static constexpr std::string_view kFull = R"({"sources": ["android/more", "android/java"], "libraries": ["android/libs.jar"], "resources": "android/res",
        "manifest_top": "android/top.xml", "manifest_application": "android/application.xml", "manifest_activity": "android/activity.xml",
        "activity_attributes": {"android:showWhenLocked": "true", "android:label": "Kit & Co"}})";
};

}  // namespace

// Acceptance: every part of player.android_java reaches the manifest at its place, and absent or {} changes no byte of it.
JAGE_TEST(android, project_java_reaches_the_manifest_and_absent_or_empty_changes_nothing) {
    const JavaProject jp;
    std::string error;
    a::ApkSettings s;
    s.package = "com.example.game";
    const std::string ordinary = a::manifest_xml(s);
    for (const char* none : {"{}", R"({"player": {}})", R"({"player": {"android_java": null}})", R"({"player": {"android_java": {}}})"}) {
        JAGE_CHECK(a::read_project_java(parse(none), jp.root, s.package, s.java, error) && s.java.empty() && a::manifest_xml(s) == ordinary);
    }
    JAGE_CHECK(a::read_project_java(parse(jp.settings(JavaProject::kFull)), jp.root, s.package, s.java, error));
    JAGE_CHECK(s.java.sources == std::vector<std::string>({"android/java/com/example/kit/Admin.java", "android/java/com/example/kit/Kiosk.java", "android/more/Extra.java"}));
    JAGE_CHECK(s.java.libraries == std::vector<std::string>({"android/libs.jar"}) && s.java.resources == "android/res" && s.java.resource_files == std::vector<std::string>({"xml/kit_admin.xml"}));
    JAGE_CHECK(s.java.manifest_top_path == "android/top.xml" && has(s.java.manifest_top, "com.example.game.UPDATES") && !has(s.java.manifest_top, "${applicationId}") && s.java.manifest_top.ends_with("</queries>\n"));
    const std::string m = a::manifest_xml(s);
    JAGE_CHECK(has(m, "android:screenOrientation=\"unspecified\" android:label=\"Kit &amp; Co\" android:showWhenLocked=\"true\">\n"));
    // a project whose own views need the framework's renderer names it, and the shell's value steps back
    a::ApkSettings views;
    views.package = s.package;
    JAGE_CHECK(a::read_project_java(parse(R"({"player": {"android_java": {"activity_attributes": {"android:hardwareAccelerated": "true"}}}})"), jp.root, views.package, views.java, error));
    JAGE_CHECK(has(a::manifest_xml(views), "android:hardwareAccelerated=\"true\">\n") && !has(a::manifest_xml(views), "android:hardwareAccelerated=\"false\""));
    const auto at = [&m](std::string_view part) { return m.find(part); };
    JAGE_CHECK(at("</uses-sdk") == std::string::npos && at("/>\n    <uses-permission android:name=\"android.permission.INTERNET\"/>") != std::string::npos && at("INTERNET") < at("<application "));
    JAGE_CHECK(at("android.intent.category.LAUNCHER") < at("PROPERTY_COMPAT_ALLOW_RESTRICTED_RESIZABILITY") && at("PROPERTY_COMPAT_ALLOW_RESTRICTED_RESIZABILITY") < at("</activity>"));
    JAGE_CHECK(at("</activity>") < at("com.example.kit.Admin") && at("com.example.kit.Admin") < at("</application>"));
    s.kiosk = true;
    s.ar = "required";
    const std::string both = a::manifest_xml(s);
    JAGE_CHECK(both.find("android.permission.CAMERA") < both.find("INTERNET") && both.find("InstallActivity") < both.find("com.example.kit.Admin") && both.find("JageBootReceiver") < both.find("com.example.kit.Admin"));
}

// A path of player.android_java stays inside the project with no link on the way, names what its key wants, and a typo is refused.
JAGE_TEST(android, project_java_paths_stay_inside_the_project) {
    const JavaProject jp;
    const jage::test::TempDir outside_tmp("android-java-outside", true);
    JAGE_CHECK(p::create_directories(p::join(outside_tmp.path(), "src")) && p::write_text(p::join(outside_tmp.path(), "src/Out.java"), "class Out {}\n"));
    std::string error;
    a::ProjectJava out;
    const auto refused = [&](std::string_view java, std::string_view why) {
        const bool ok = !a::read_project_java(parse(jp.settings(java)), jp.root, "com.example.game", out, error) && has(error, why);
        if (!ok) std::printf("  refusal of %.*s: %s\n", static_cast<int>(java.size()), java.data(), error.c_str());
        return ok;
    };
    JAGE_CHECK(refused(R"([])", "player.android_java is an object of sources, libraries, resources"));
    JAGE_CHECK(refused(R"({"source": ["android/java"]})", "player.android_java.source is no key of it"));
    JAGE_CHECK(refused(R"({"sources": "android/java"})", "player.android_java.sources is a list of paths inside the project"));
    JAGE_CHECK(refused(R"({"sources": ["../x"]})", "names ../x, not a path inside the project"));
    JAGE_CHECK(refused(R"({"sources": ["/tmp"]})", "names /tmp, not a path inside the project"));
    JAGE_CHECK(refused(R"({"sources": [7]})", "not a path inside the project"));
    JAGE_CHECK(refused(R"({"sources": ["android/missing"]})", "names android/missing, which is no folder of the project"));
    JAGE_CHECK(refused(R"({"sources": ["android/libs.jar"]})", "which is no folder of the project"));
    JAGE_CHECK(refused(R"({"sources": ["android/res"]})", "names android/res, which holds no .java file"));
    JAGE_CHECK(refused(R"({"sources": ["android/java", "android/java"]})", "twice"));
    JAGE_CHECK(refused(R"({"libraries": ["android/java"]})", "names android/java, which is no file of the project"));
    JAGE_CHECK(refused(R"({"manifest_top": "android/none.xml"})", "player.android_java.manifest_top names android/none.xml, which is no file of the project"));
    JAGE_CHECK(refused(R"({"resources": "android/top.xml"})", "player.android_java.resources names android/top.xml, which is no folder of the project"));
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(p::join(outside_tmp.path(), "src").c_str(), p::join(jp.root, "linked").c_str()) == 0);
    JAGE_CHECK(refused(R"({"sources": ["linked"]})", "names linked, which passes through a link: name the project's own folder"));
    JAGE_CHECK(::symlink(p::join(outside_tmp.path(), "src").c_str(), p::join(jp.root, "android/java/inner").c_str()) == 0);
    JAGE_CHECK(refused(R"({"sources": ["android/java"]})", "player.android_java.sources: android/java/inner is a link, which could name any file of the machine"));
    JAGE_CHECK(::unlink(p::join(jp.root, "android/java/inner").c_str()) == 0);
    JAGE_CHECK(::symlink(p::join(outside_tmp.path(), "src/Out.java").c_str(), p::join(jp.root, "android/Out.jar").c_str()) == 0);
    JAGE_CHECK(refused(R"({"libraries": ["android/Out.jar"]})", "names android/Out.jar, which passes through a link: name the project's own file"));
    JAGE_CHECK(::unlink(p::join(jp.root, "android/Out.jar").c_str()) == 0 && ::unlink(p::join(jp.root, "linked").c_str()) == 0);
#endif
    JAGE_CHECK(a::read_project_java(parse(jp.settings(R"({"sources": ["android/java"]})")), jp.root, "com.example.game", out, error) && out.sources.size() == 2);
}

// The engine's own entries stay the engine's: a fragment that writes them, a source of the shell's package, an .aar, a resource named as
// one of the engine's, and an attribute the shell sets are refused with the reason.
JAGE_TEST(android, project_java_cannot_replace_the_engines_entries) {
    const JavaProject jp;
    std::string error;
    a::ProjectJava out;
    const auto refused = [&](std::string_view file, std::string_view text, std::string_view java, std::string_view why) {
        if (!file.empty()) JAGE_CHECK(p::create_directories(std::string(p::parent_path(p::join(jp.root, file)))) && p::write_text(p::join(jp.root, file), text));
        const bool ok = !a::read_project_java(parse(jp.settings(java)), jp.root, "com.example.game", out, error) && has(error, why);
        if (!ok) std::printf("  refusal of %.*s: %s\n", static_cast<int>(java.size()), java.data(), error.c_str());
        if (!file.empty()) JAGE_CHECK(p::remove_file(p::join(jp.root, file)));
        return ok;
    };
    const char* top = R"({"manifest_top": "android/bad.xml"})";
    const char* app = R"({"manifest_application": "android/bad.xml"})";
    const char* act = R"({"manifest_activity": "android/bad.xml"})";
    JAGE_CHECK(refused("android/bad.xml", "<manifest/>", top, "player.android_java.manifest_top: android/bad.xml holds <manifest, which the engine writes: a fragment holds the elements before the application"));
    JAGE_CHECK(refused("android/bad.xml", "<uses-sdk android:minSdkVersion=\"21\"/>", top, "holds <uses-sdk, which the engine writes"));
    JAGE_CHECK(refused("android/bad.xml", "</application><application>", app, "holds <application, which the engine writes: a fragment holds the elements inside the application"));
    JAGE_CHECK(refused("android/bad.xml", "<activity android:name=\"io.jage.shell.JageActivity\"/>", app, "names a class of the engine's shell (io.jage.shell)"));
    JAGE_CHECK(refused("android/bad.xml", "</activity><activity android:name=\"x.Y\">", act, "holds <activity, which the shell's activity cannot take"));
    JAGE_CHECK(refused("android/bad.xml", "<meta-data android:name=\"android.app.lib_name\" android:value=\"other\"/>", act, "holds android.app.lib_name"));
    JAGE_CHECK(refused("android/java/io/jage/shell/JageActivity.java", "// mine\n/* also */\npackage io.jage.shell;\nclass JageActivity {}\n", R"({"sources": ["android/java"]})",
                       "android/java/io/jage/shell/JageActivity.java is in the package io.jage.shell, the engine's shell"));
    JAGE_CHECK(refused("android/java/Sub.java", "package io.jage.shell.extra;\nclass Sub {}\n", R"({"sources": ["android/java"]})", "is in the package io.jage.shell.extra, the engine's shell"));
    JAGE_CHECK(refused("android/kit.aar", "PK", R"({"libraries": ["android/kit.aar"]})", "names android/kit.aar, an Android library with its own manifest and resources, which jage build does not merge"));
    JAGE_CHECK(refused("android/kit.zip", "PK", R"({"libraries": ["android/kit.zip"]})", "names android/kit.zip, which is no class jar (.jar)"));
    const char* res = R"({"resources": "android/res"})";
    JAGE_CHECK(refused("android/res/mipmap-hdpi/ic_launcher.png", "png", res, "android/res/mipmap-hdpi/ic_launcher.png names the resource ic_launcher, which the engine's APK holds itself"));
    JAGE_CHECK(refused("android/res/xml-v31/device_admin.xml", "<device-admin/>", res, "names the resource device_admin"));
    JAGE_CHECK(refused("android/res/values/styles.xml", "<resources><style name=\"JageTheme\"/></resources>", res, "android/res/values/styles.xml names the resource JageTheme"));
    JAGE_CHECK(refused("android/res/values-de/colors.xml", "<resources><color name=\"jage_background\">#000</color></resources>", res, "names the resource jage_background"));
    JAGE_CHECK(p::create_directories(p::join(jp.root, "android/empty")));
    JAGE_CHECK(refused("", "", R"({"resources": "android/empty"})", "player.android_java.resources names android/empty, which holds no resource"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": ["android:showWhenLocked"]})", "player.android_java.activity_attributes is an object of android:<attribute> and its value"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": {"showWhenLocked": "true"}})", "names showWhenLocked, not an attribute android:<name>"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": {"android:show\"x": "true"}})", "not an attribute android:<name>"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": {"android:exported": "false"}})", "names android:exported, which the shell's activity sets itself"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": {"android:screenOrientation": "portrait"}})", "which the shell's activity sets itself: set player.orientation"));
    JAGE_CHECK(refused("", "", R"({"activity_attributes": {"android:showWhenLocked": true}})", "player.android_java.activity_attributes.android:showWhenLocked is not a string"));
    JAGE_CHECK(a::read_project_java(parse(jp.settings(JavaProject::kFull)), jp.root, "com.example.game", out, error));
}

// A provisioned device names its owner by the receiver's full class name (manual 28, "Kiosk"): player.android_admin_receiver gives another one, and
// the source, the activity, the manifest and the owner command carry it.
JAGE_TEST(android, a_kiosk_s_admin_receiver_takes_the_class_name_the_project_gives) {
    b::AppSettings app;
    a::ApkSettings s;
    std::string error;
    const auto read = [&](const char* text) { return b::read_app_settings(parse(text), "Game", app, error) && a::read_apk_settings(parse(text), app, 0, false, s, error); };
    JAGE_CHECK(read(R"({"player":{"android_kiosk":true,"android_package":"com.example.game"}})") && s.admin_receiver == a::kDeviceAdmin);
    const auto own = a::shell_sources(s);
    JAGE_CHECK(own.size() == 4 && own[2].file == "JageDeviceAdminReceiver.java" && a::java_package(own[2].text) == "io.jage.shell");
    JAGE_CHECK(read(R"({"player":{"android_kiosk":true,"android_package":"com.example.game","android_admin_receiver":"com.example.old.Owner","android_data_folder":"game-data"},"framework":true})"));
    const auto named = a::shell_sources(s);
    JAGE_CHECK(named.size() == 4 && named[2].file == "Owner.java" && a::java_package(named[2].text) == "com.example.old" && has(named[2].text, "public final class Owner extends android.app.admin.DeviceAdminReceiver"));
    JAGE_CHECK(has(named[0].text, "new ComponentName(this, com.example.old.Owner.class)") && !has(named[0].text, "JageDeviceAdminReceiver"));
    JAGE_CHECK(has(a::manifest_xml(s), "<receiver android:name=\"com.example.old.Owner\"") && a::device_owner_command(s) == "adb -s <serial> shell dpm set-device-owner com.example.game/com.example.old.Owner");
    JAGE_CHECK(has(a::backup_xml(s, false), "path=\"game-data/jage-storage/local\""));
    JAGE_CHECK(!read(R"({"player":{"android_admin_receiver":"Owner"}})") && has(error, "player.android_admin_receiver"));
    JAGE_CHECK(!read(R"({"player":{"android_admin_receiver":"io.jage.shell.JageActivity"}})") && has(error, "engine's shell"));
    JAGE_CHECK(!read(R"({"player":{"android_data_folder":"../files"}})") && has(error, "player.android_data_folder"));
}

// The package a source declares, as javac reads it: after comments and a byte order mark, none for the default package.
JAGE_TEST(android, java_package_reads_the_declaration) {
    JAGE_CHECK(a::java_package("package a.b;") == "a.b" && a::java_package("\xEF\xBB\xBF// x\n/* y; package z; */\n  package  com.example . kit ;\nclass K {}") == "com.example.kit");
    JAGE_CHECK(a::java_package("class K {}").empty() && a::java_package("packaged x;").empty() && a::java_package("import a.b;\npackage c;").empty() && a::java_package("").empty());
    // comments between the parts of the name cannot hide the shell's package
    JAGE_CHECK(a::java_package("package/**/io.jage.shell;") == "io.jage.shell" && a::java_package("package io.jage/* x */.shell // y\n;") == "io.jage.shell");
}

// Acceptance: d8 may write classes2.dex and on; the APK packs them after classes.dex by number, before resources.arsc.
JAGE_TEST(android, further_dex_files_follow_classes_dex_by_number) {
    std::vector<std::string> names = {"resources.arsc", "classes10.dex", "classes2.dex", "AndroidManifest.xml", "classes.dex", "assets/classes3.dex", "classes02.dex", "classes1.dex"};
    std::sort(names.begin(), names.end(), [](const std::string& x, const std::string& y) { return a::apk_entry_before(x, y); });
    JAGE_CHECK(names == std::vector<std::string>({"AndroidManifest.xml", "classes.dex", "classes2.dex", "classes10.dex", "resources.arsc", "assets/classes3.dex", "classes02.dex", "classes1.dex"}));
    JAGE_CHECK(!a::stored_entry("classes2.dex"));
}

#if !defined(_WIN32)
// aapt2 validates what the fragments hold: its refusal comes back with the paths of the project's parts and of the whole manifest.
JAGE_TEST(android, an_aapt2_refusal_names_the_projects_parts) {
    const Fixture f = make_fixture("android-java-aapt2");
    const std::string aapt2 = p::join(f.dir, "aapt2");
    JAGE_CHECK(p::write_text(aapt2, "#!/bin/sh\nset -eu\nif [ \"${1:-}\" = link ]; then echo 'AndroidManifest.xml:12: error: unexpected element <reciever> found in <manifest><application>.' >&2; exit 1; fi\nexit 0\n"));
    JAGE_CHECK(::chmod(aapt2.c_str(), 0755) == 0);
    std::string error;
    a::ApkJob job;
    job.tools.aapt2 = aapt2;
    job.settings.package = "com.example.game";
    job.settings.java.manifest_application = "        <reciever/>\n";
    job.settings.java.manifest_application_path = "android/application.xml";
    job.settings.java.resources = "android/res";
    job.project = f.project;
    job.out = f.out;
    job.apk_name = "x.apk";
    JAGE_CHECK(b::read_app_settings(parse("{}"), "x", job.app, error));
    a::PackageInputs prepared;
    JAGE_CHECK(!a::prepare_package(job, prepared, error) && has(error, "aapt2 link failed with exit code 1:\nAndroidManifest.xml:12: error: unexpected element <reciever>"));
    JAGE_CHECK(has(error, "(the project's parts of player.android_java in it: android/application.xml, android/res; ") && has(error, "apk-work/AndroidManifest.xml is the whole manifest)"));
    std::string manifest;
    JAGE_CHECK(p::read_text(p::join(f.out, "apk-work/AndroidManifest.xml"), manifest) && has(manifest, "        <reciever/>\n    </application>"));
}

// aapt2's stand-in for resources: compile carries the zip's res folder into <out>.d beside an empty <out>, link carries the manifest and every compiled folder.
constexpr const char* kAapt2ResourceStandIn =
    "if [ \"${1:-}\" = compile ]; then z=; o=; while [ $# -gt 0 ]; do case \"$1\" in --zip) z=${2:-};; -o) o=${2:-};; esac; shift; done; "
    ": \"${z:?aapt2 compile needs --zip}\" \"${o:?aapt2 compile needs -o}\"; [ -f \"$z\" ] || exit 2; "
    "python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' \"$z\" \"$o.x\"; mkdir -p \"$o.d\"; cp -R \"${o:?}.x/res/.\" \"${o:?}.d/\"; : > \"$o\"; fi\n"
    "if [ \"${1:-}\" = link ]; then z=; while [ $# -gt 0 ]; do case \"$1\" in -o) o=$2;; --manifest) m=$2;; *.zip) z=\"$z $1\";; esac; shift; done; "
    "cp \"${m:?}\" \"${o:?}/AndroidManifest.xml\"; mkdir -p \"$o/res\"; for r in $z; do cp -R \"${r:?}.d/.\" \"${o:?}/res/\"; done; fi\n";

// An APK build of the fixture with stand-in tools: aapt2 links the text manifest, javac and d8 carry the class names into classes.dex,
// zipalign and apksigner copy.
static bool stand_in_apk_build(const Fixture& f, b::BuildResult& r, std::string& error, const std::vector<std::string>& census_modules = {}) {
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    const auto script = [](const std::string& path, std::string_view body) { JAGE_CHECK(p::write_text(path, "#!/bin/sh\nset -eu\n" + std::string(body)) && ::chmod(path.c_str(), 0755) == 0); };
    script(p::join(tools, "aapt2"), "if [ \"${1:-}\" = link ]; then while [ $# -gt 0 ]; do case \"$1\" in -o) o=$2;; --manifest) m=$2;; esac; shift; done; cp \"${m:?}\" \"${o:?}/AndroidManifest.xml\"; fi\n");
    script(p::join(tools, "zipalign"), "cp \"${5:?}\" \"${6:?}\"\n");
    script(p::join(jdk, "bin/javac"), "while [ $# -gt 0 ]; do case \"$1\" in -d) d=$2; shift;; *.java) n=$(basename \"$1\" .java); echo \"$n\" > \"${d:?}/$n.class\";; esac; shift; done\n");
    script(p::join(jdk, "bin/java"), "case \" $* \" in *com.android.tools.r8.D8*) while [ $# -gt 0 ]; do case \"$1\" in --output) o=$2; shift;; *.class) cat \"$1\" >> \"${o:?}/classes.dex\";; esac; shift; done;;\n"
                                     "*) while [ $# -gt 0 ]; do case \"$1\" in --out) o=$2; shift;; esac; last=$1; shift; done; cp \"${last:?}\" \"${o:?}\";; esac\n");
    script(p::join(jdk, "bin/keytool"), "exit 1\n");
    JAGE_CHECK(p::write_text(p::join(tools, "lib/d8.jar"), "stand-in") && p::write_text(p::join(tools, "lib/apksigner.jar"), "stand-in") && p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    const std::string keystore = p::join(f.dir, "debug.keystore");
    JAGE_CHECK(p::write_text(keystore, "stand-in keystore"));
    std::string had_keystore;
    const bool had = p::get_env("JAGE_ANDROID_DEBUG_KEYSTORE", had_keystore);
    JAGE_CHECK(p::set_env("JAGE_ANDROID_DEBUG_KEYSTORE", keystore));
    b::BuildOptions o = android_options(f);
    o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
    o.census_modules = census_modules;
    const bool built = b::build_project(o, r, error);
    if (had) (void)p::set_env("JAGE_ANDROID_DEBUG_KEYSTORE", had_keystore);
    else (void)p::unset_env("JAGE_ANDROID_DEBUG_KEYSTORE");
    return built;
}

// The Android exporter's own build reads no Steam setting: the Spacewar id a desktop release refuses builds an APK, with the note.
JAGE_TEST(android, an_apk_build_reads_no_steam_app_id) {
    const Fixture f = make_fixture("android-steam-app-id");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), text));
    j::Value doc = parse(text);
    j::Value* settings = doc.find("settings");
    JAGE_CHECK(settings != nullptr);
    if (settings->find("player") == nullptr) settings->as_object().emplace_back("player", j::Value(j::Object{}));
    settings->find("player")->as_object().emplace_back("steam_app_id", j::Value(std::int64_t{480}));
    JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(doc)));
    b::BuildResult r;
    std::string error;
    const bool built = stand_in_apk_build(f, r, error);
    jage::test::check(built, error.c_str());
    JAGE_CHECK(std::any_of(r.notes.begin(), r.notes.end(), [](const std::string& x) { return x == "player.steam_app_id is the desktop client's: an Android build does not enforce a Steam client app id"; }));
    (void)p::remove_directory(f.dir);
}

// Acceptance: a package's Java class and manifest part, relative to the package, reach the APK of a project that declares it.
JAGE_TEST(android, a_packages_java_class_and_manifest_part_reach_the_apk) {
    const Fixture f = make_fixture("android-package-java");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    const std::string kit = p::join(f.dir, "kit");
    JAGE_CHECK(p::create_directories(p::join(kit, "source")) && p::create_directories(p::join(kit, "assets")) && p::create_directories(p::join(kit, "android/java/com/example/kit")));
    JAGE_CHECK(p::write_text(p::join(kit, "source/Kit.csproj"), "<Project />") && p::write_text(p::join(kit, "assets/kit.txt"), "kit"));
    JAGE_CHECK(p::write_text(p::join(kit, "android/java/com/example/kit/KitAdmin.java"), "package com.example.kit;\npublic final class KitAdmin {}\n"));
    JAGE_CHECK(p::write_text(p::join(kit, "android/application.xml"), "        <receiver android:name=\"com.example.kit.KitAdmin\" android:exported=\"false\"/>\n"));
    JAGE_CHECK(p::write_text(p::join(kit, "package.json"), R"({"name": "kit", "version": "1.0", "project": "source/Kit.csproj", "assets": "assets", "licence": "MIT",
        "android_java": {"sources": ["android/java"], "manifest_application": "android/application.xml"}})"));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), text));
    j::Value doc = parse(text);
    doc.set("packages", parse(R"([{"name": "kit", "version": "1.0", "prefix": "kitbase", "path": "../kit"}])"));
    JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(doc)));
    b::BuildResult r;
    std::string error;
    const bool built = stand_in_apk_build(f, r, error);
    jage::test::check(built, error.c_str());
    a::ApkTree apk;
    std::vector<std::uint8_t> manifest, dex;
    JAGE_CHECK(apk.open(r.app, "", error) && apk.read("AndroidManifest.xml", manifest) && apk.read("classes.dex", dex));
    const std::string manifest_text(manifest.begin(), manifest.end()), dex_text(dex.begin(), dex.end());
    JAGE_CHECK(has(manifest_text, "        <receiver android:name=\"com.example.kit.KitAdmin\" android:exported=\"false\"/>\n    </application>"));
    JAGE_CHECK(has(dex_text, "KitAdmin\n") && has(dex_text, "JageActivity\n") && has(dex_text, "JageCallback\n"));
    JAGE_CHECK(std::any_of(r.report_lines.begin(), r.report_lines.end(), [](const std::string& l) { return has(l, "package kit java: 1 sources, 0 libraries, 0 resources, 1 manifest fragments"); }));
    (void)p::remove_directory(f.dir);
}

// The package names the software that is in it: of the catalogue's rows those without a condition, not C#'s, ARCore's or a font's this app lacks.
JAGE_TEST(android, an_apk_names_only_the_software_in_it) {
    const Fixture f = make_fixture("android-notices");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[
            {"name":"Vulkan-Headers","feature":"","file":"","text":"Vulkan licence\n"},
            {"name":"JAGE Engine","feature":"","file":"","text":"JAGE licence\n"},
            {"name":".NET NativeAOT runtime pack","feature":"csharp","file":"","text":"NativeAOT licence\n"},
            {"name":"ARCore SDK for Android","feature":"arcore","file":"","text":"ARCore licence\n"},
            {"name":"Noto Sans Thai","feature":"","file":"fonts/OFL-NotoSansThai.txt","text":"Thai licence\n"}]})"));
    b::BuildResult r;
    std::string error;
    const bool built = stand_in_apk_build(f, r, error);
    jage::test::check(built, error.c_str());
    a::ApkTree apk;
    std::vector<std::uint8_t> notices;
    JAGE_CHECK(apk.open(r.app, "", error) && apk.read("assets/THIRD_PARTY_NOTICES.txt", notices));
    JAGE_CHECK(std::string(notices.begin(), notices.end()) == "Third-party software in JAGE and in the games built with it\n\nJAGE licence\nVulkan licence\n");
    (void)p::remove_directory(f.dir);
}

// Bug (data loss): beside this project's Android build from before the marker, any .apk at the folder's top counted as that build's and was removed.
JAGE_TEST(android, another_apk_beside_an_earlier_build_without_the_marker_is_refused_and_kept) {
    const Fixture f = make_fixture("android-out-apk");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    b::BuildResult r;
    std::string error, text;
    const bool built = stand_in_apk_build(f, r, error);
    jage::test::check(built, error.c_str());
    JAGE_CHECK(p::remove_file(p::join(f.out, ".jage-build")) && p::write_text(p::join(f.out, "Holiday.apk"), "mine"));
    JAGE_CHECK(!stand_in_apk_build(f, r, error) && has(error, "files of no build: refusing to replace it (it holds Holiday.apk)"));
    JAGE_CHECK(p::read_text(p::join(f.out, "Holiday.apk"), text) && text == "mine");
    // the build's own package, named after its product, is that build's
    const bool again = p::remove_file(p::join(f.out, "Holiday.apk")) && stand_in_apk_build(f, r, error);
    jage::test::check(again && p::exists(p::join(f.out, ".jage-build")), error.c_str());
    (void)p::remove_directory(f.dir);
}

// Acceptance: a closure's manifest parts, native libraries and modules reach the APK in closure order for both ABIs; a package
// that lacks an ABI of player.android_abis is refused naming it; the closure's host-key module feeds the census, and a package without one is refused.
JAGE_TEST(android, a_closure_reaches_the_apk_in_its_order) {
    const Fixture f = make_fixture("android-package-closure");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    const auto write = [](const std::string& file, const std::vector<std::uint8_t>& bytes) { return p::create_directories(std::string(p::parent_path(file))) && p::write_file(file, bytes); };
    const auto text = [](std::string_view t) { return std::vector<std::uint8_t>(t.begin(), t.end()); };
    const std::string zeta = p::join(f.dir, "zeta"), alpha = p::join(f.dir, "alpha");
    for (const auto& [abi, bytes] : {std::pair{std::string("arm64-v8a"), elf(183, 0x4000)}, std::pair{std::string("armeabi-v7a"), elf32()}}) {
        JAGE_CHECK(write(p::join(zeta, "native/" + abi + "/libzeta.so"), bytes) && write(p::join(zeta, "modules/" + abi + "/libzetamod.so"), bytes));
    }
    JAGE_CHECK(write(p::join(zeta, "android/application.xml"), text("        <meta-data android:name=\"zeta\" android:value=\"1\"/>\n")));
    JAGE_CHECK(write(p::join(alpha, "android/application.xml"), text("        <meta-data android:name=\"alpha\" android:value=\"1\"/>\n")));
    const std::string zeta_both = R"({"name":"zeta","version":"1.0.0","licence":"MIT","android_java":{"manifest_application":"android/application.xml"},)"
                                  R"("native_libraries":{"arm64-v8a":["native/arm64-v8a/libzeta.so"],"armeabi-v7a":["native/armeabi-v7a/libzeta.so"]},)"
                                  R"("modules":{"arm64-v8a":["modules/arm64-v8a/libzetamod.so"],"armeabi-v7a":["modules/armeabi-v7a/libzetamod.so"]})";
    JAGE_CHECK(write(p::join(zeta, "package.json"), text(zeta_both + "}")));
    JAGE_CHECK(write(p::join(alpha, "package.json"), text(R"({"name":"alpha","version":"1.0.0","licence":"MIT","android_java":{"manifest_application":"android/application.xml"},)"
                                                         R"("dependencies":[{"name":"zeta","range":{"from":"1.0.0","below":"2.0.0"}}]})")));
    for (const char* folder : {"../zeta", "../alpha"}) {
        const std::vector<std::string_view> add = {"add", folder, "--project", f.project};
        JAGE_CHECK(b::package_command(add) == 0);
    }
    b::BuildResult r;
    std::string error;
    const bool built = stand_in_apk_build(f, r, error);
    jage::test::check(built, error.c_str());
    a::ApkTree apk;
    std::vector<std::uint8_t> manifest, bytes;
    JAGE_CHECK(apk.open(r.app, "", error) && apk.read("AndroidManifest.xml", manifest));
    const std::string manifest_text(manifest.begin(), manifest.end());
    const std::size_t zeta_at = manifest_text.find("android:name=\"zeta\""), alpha_at = manifest_text.find("android:name=\"alpha\"");
    JAGE_CHECK(zeta_at != std::string::npos && alpha_at != std::string::npos && zeta_at < alpha_at);
    for (const char* abi : {"arm64-v8a", "armeabi-v7a"})
        for (const char* lib : {"libzeta.so", "libzetamod.so"}) JAGE_CHECK(apk.read(std::string("lib/") + abi + "/" + lib, bytes) && !bytes.empty());
    // a package library under the name of the runtime's player library
    for (const char* abi : {"arm64-v8a", "armeabi-v7a"})
        JAGE_CHECK(write(p::join(zeta, std::string("evil/") + abi + "/libjage_player.so"), std::string(abi) == "arm64-v8a" ? elf(183, 0x4000) : elf32()));
    JAGE_CHECK(write(p::join(zeta, "package.json"), text(R"({"name":"zeta","version":"1.0.0","licence":"MIT","native_libraries":{"arm64-v8a":["evil/arm64-v8a/libjage_player.so"],"armeabi-v7a":["evil/armeabi-v7a/libjage_player.so"]}})")));
    const bool evil_built = stand_in_apk_build(f, r, error);
    JAGE_CHECK(!evil_built && has(error, "package zeta's native library libjage_player.so: module libjage_player.so is the name of a library the build packs itself"));
    // a package without the second ABI of player.android_abis
    JAGE_CHECK(write(p::join(zeta, "package.json"), text(R"({"name":"zeta","version":"1.0.0","licence":"MIT","native_libraries":{"arm64-v8a":["native/arm64-v8a/libzeta.so"]}})")));
    JAGE_CHECK(!stand_in_apk_build(f, r, error) && has(error, "package zeta 1.0.0 has no native_libraries for the Android ABI armeabi-v7a, which player.android_abis lists"));
    // a census that plays here: the package's module for this machine plays it, and a package without one is refused
    JAGE_CHECK(write(p::join(zeta, "package.json"), text(zeta_both + "}")));
    for (const auto& [dir, abi] : {std::pair{f.runtime, "arm64-v8a"}, std::pair{f.runtime32, "armeabi-v7a"}})
        JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), std::string(R"({"platform": "android", "abi": ")") + abi + R"(", "commit": ")" + jage::build::engine_commit_name() + R"(", "version": ")" + jage::build::engine_version_name() + R"(", "shaders": "precompiled", "graphics": "vulkan", "manifest_key": ""})"));
    const std::string host = b::host_library_key();
    // the census plays on this machine's graphics device: without one the build refuses before it counts the closure's modules
    if (!jage::test::require_graphics_device(b::detail::graphics_device_present(), "the closure's census")) {
        JAGE_CHECK(!stand_in_apk_build(f, r, error) && has(error, "an android client's shader census plays on this machine's graphics device: no native graphics device"));
        (void)p::remove_directory(f.dir);
        return;
    }
    JAGE_CHECK(!stand_in_apk_build(f, r, error) && has(error, "package zeta 1.0.0 brings a module for android and none for " + host + ", this machine's key"));
    std::vector<std::uint8_t> module;
    JAGE_CHECK(p::read_file(JAGE_TEST_GAMEPLAY_MODULE, module) && write(p::join(zeta, "modules/" + host + "/libzetamod.dylib"), module));
    const std::string zeta_host = zeta_both.substr(0, zeta_both.size() - 1) + R"(,")" + host + R"(":["modules/)" + host + R"(/libzetamod.dylib"]})";
    JAGE_CHECK(write(p::join(zeta, "package.json"), text(zeta_host + "}")));
    // a package with a module for this machine alone (a tool) plays no census of an APK
    JAGE_CHECK(write(p::join(alpha, "modules/" + host + "/libalphatool.dylib"), module));
    JAGE_CHECK(write(p::join(alpha, "package.json"), text(R"({"name":"alpha","version":"1.0.0","licence":"MIT","android_java":{"manifest_application":"android/application.xml"},"modules":{")" + host +
                                                         R"(":["modules/)" + host + R"(/libalphatool.dylib"]},"dependencies":[{"name":"zeta","range":{"from":"1.0.0","below":"2.0.0"}}]})")));
    // the census counts zeta's module for this machine and not alpha's tool: past the count, the census in this test process starts the
    // test binary as its child, which ends the run
    JAGE_CHECK(!stand_in_apk_build(f, r, error) && has(error, "the shader census run of the boot scenes") && !has(error, "--census-module or player.census_modules"));
    // through the jage binary the census plays with zeta's module (alpha without its tool: a second copy of the test game's module
    // declares its systems twice)
    JAGE_CHECK(write(p::join(alpha, "package.json"), text(R"({"name":"alpha","version":"1.0.0","licence":"MIT","android_java":{"manifest_application":"android/application.xml"},)"
                                                         R"("dependencies":[{"name":"zeta","range":{"from":"1.0.0","below":"2.0.0"}}]})")));
    const std::string sdk = p::join(f.dir, "sdk"), jdk = p::join(f.dir, "jdk"), keystore = p::join(f.dir, "debug.keystore"), out = p::join(f.dir, "out-census");
    const std::string_view args[] = {"build", f.project, "--platform", "android", "--out", out, "--runtime", f.runtime, "--runtime", f.runtime32, "--sdk", sdk, "--jdk", jdk, "--json"};
    p::ProcessResult census;
    const std::vector<std::pair<std::string, std::string>> census_env = {{"JAGE_ANDROID_DEBUG_KEYSTORE", keystore}, {"JAGE_BATCH", "1"}};
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, census, {}, census_env));
    if (census.exit_code != 0) {
        std::string kept;
        (void)p::read_text(p::join(f.project, "cache/build/census-failed/run-1.txt"), kept);
        std::printf("    jage build with the census exits %d: %s\n    census run: %s\n", census.exit_code, (census.stdout_text + census.stderr_text).substr(0, 1500).c_str(), kept.substr(0, 3000).c_str());
    }
    const j::Value report = census.exit_code == 0 ? parse(census.stdout_text) : j::Value();
    const j::Value* runs = report.find("shaders") != nullptr ? report.find("shaders")->find("census_runs") : nullptr;
    JAGE_CHECK(census.exit_code == 0 && runs != nullptr && runs->as_int() > 0);
    (void)p::remove_directory(f.dir);
}

// Acceptance: player.android_icon_foreground, _background and _monochrome reach the APK as the <adaptive-icon> XML and the three layers at the
// 108 dp of every density, beside the legacy icon, and two builds of them are the same bytes; a colour background is a colour resource; a layer without its pair is refused.
JAGE_TEST(android, an_adaptive_icon_with_three_layers_reaches_the_apk_beside_the_legacy_icon) {
    const Fixture f = make_fixture("android-adaptive-icon");
    for (const std::string& rt : {f.runtime, f.runtime32})
        JAGE_CHECK(p::write_text(p::join(rt, "runtime-notices.json"), R"({"version":1,"platform":"android","entries":[{"name":"Fixture","feature":"","text":"fixture licence\n"}]})"));
    const auto layer = [&](const char* file, std::uint32_t size, std::array<std::uint8_t, 4> rgba) {
        jage::assets::Image image;
        image.width = image.height = size;
        for (std::size_t i = 0; i < std::size_t{size} * size; ++i) image.pixels.insert(image.pixels.end(), rgba.begin(), rgba.end());
        JAGE_CHECK(p::create_directories(p::join(f.project, "art")) && p::write_file(p::join(f.project, std::string("art/") + file), jage::assets::encode_png(image)));
    };
    layer("foreground.png", 864, {200, 30, 30, 255});
    layer("background.png", 432, {30, 60, 200, 255});
    layer("monochrome.png", 432, {255, 255, 255, 200});
    std::string text;
    JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), text));
    j::Value doc = parse(text);
    j::Value settings = doc.find("settings") != nullptr ? *doc.find("settings") : j::Value(j::Object{});
    std::string error;
    JAGE_CHECK(b::set_app_setting(settings, "android_icon_foreground", j::Value("art/foreground.png"), error));
    JAGE_CHECK(b::set_app_setting(settings, "android_icon_background", j::Value("art/background.png"), error));
    JAGE_CHECK(b::set_app_setting(settings, "android_icon_monochrome", j::Value("art/monochrome.png"), error));
    doc.set("settings", settings);
    JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(doc)));
    // stand-in tools: aapt2 links the text manifest and carries the compiled resource folders into the output, the rest copies
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    const auto script = [](const std::string& path, std::string_view body) { JAGE_CHECK(p::write_text(path, "#!/bin/sh\nset -eu\n" + std::string(body)) && ::chmod(path.c_str(), 0755) == 0); };
    script(p::join(tools, "aapt2"), kAapt2ResourceStandIn);
    script(p::join(tools, "zipalign"), "cp \"${5:?}\" \"${6:?}\"\n");
    script(p::join(jdk, "bin/javac"), "while [ $# -gt 0 ]; do case \"$1\" in -d) d=$2; shift;; *.java) n=$(basename \"$1\" .java); echo \"$n\" > \"${d:?}/$n.class\";; esac; shift; done\n");
    script(p::join(jdk, "bin/java"), "case \" $* \" in *com.android.tools.r8.D8*) while [ $# -gt 0 ]; do case \"$1\" in --output) o=$2; shift;; *.class) cat \"$1\" >> \"${o:?}/classes.dex\";; esac; shift; done;;\n"
                                     "*) while [ $# -gt 0 ]; do case \"$1\" in --out) o=$2; shift;; esac; last=$1; shift; done; cp \"${last:?}\" \"${o:?}\";; esac\n");
    script(p::join(jdk, "bin/keytool"), "exit 1\n");
    JAGE_CHECK(p::write_text(p::join(tools, "lib/d8.jar"), "stand-in") && p::write_text(p::join(tools, "lib/apksigner.jar"), "stand-in") && p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    const std::string keystore = p::join(f.dir, "debug.keystore");
    JAGE_CHECK(p::write_text(keystore, "stand-in keystore"));
    std::string had_keystore;
    const bool had = p::get_env("JAGE_ANDROID_DEBUG_KEYSTORE", had_keystore);
    JAGE_CHECK(p::set_env("JAGE_ANDROID_DEBUG_KEYSTORE", keystore));
    const auto build = [&](const std::string& out, b::BuildResult& r) {
        b::BuildOptions o = android_options(f);
        o.out = out;
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        std::string why;
        const bool built = b::build_project(o, r, why);
        jage::test::check(built, why.c_str());
        return built;
    };
    b::BuildResult first, twin;
    const bool built = build(f.out, first) && build(f.out + "-twin", twin);
    // a background that names a colour: the same project with it set
    JAGE_CHECK(b::set_app_setting(settings, "android_icon_background", j::Value("#1a73e8"), error));
    doc.set("settings", settings);
    JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(doc)));
    b::BuildResult coloured;
    const bool built_colour = build(f.out + "-colour", coloured);
    if (had) (void)p::set_env("JAGE_ANDROID_DEBUG_KEYSTORE", had_keystore);
    else (void)p::unset_env("JAGE_ANDROID_DEBUG_KEYSTORE");
    if (built) {
        a::ApkTree apk;
        JAGE_CHECK(apk.open(first.app, "", error));
        std::vector<std::uint8_t> bytes;
        const auto read = [&](const std::string& name) { bytes.clear(); return apk.read(name, bytes) ? std::string(bytes.begin(), bytes.end()) : std::string("<missing " + name + ">"); };
        // the XML of the page's example: the layers by name, the monochrome one only when set
        JAGE_CHECK(read("res/mipmap-anydpi-v26/ic_launcher.xml") ==
                   "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<adaptive-icon xmlns:android=\"http://schemas.android.com/apk/res/android\">\n"
                   "    <background android:drawable=\"@mipmap/ic_launcher_background\"/>\n    <foreground android:drawable=\"@mipmap/ic_launcher_foreground\"/>\n"
                   "    <monochrome android:drawable=\"@mipmap/ic_launcher_monochrome\"/>\n</adaptive-icon>\n");
        JAGE_CHECK(has(read("AndroidManifest.xml"), "android:icon=\"@mipmap/ic_launcher\""));
        // a layer is 108 dp: 108 pixels at mdpi, 4 times that at xxxhdpi; the legacy icon keeps its 48 to 192
        const auto is = [&](const std::string& name, std::uint32_t size, std::array<std::uint8_t, 4> rgba) {
            jage::assets::Image image;
            std::string reason;
            bytes.clear();
            if (!apk.read(name, bytes) || !jage::assets::decode_image(bytes, image, reason) || image.width != size || image.height != size || image.pixels.size() != std::size_t{size} * size * 4) return false;
            return std::equal(rgba.begin(), rgba.end(), image.pixels.begin()) && std::equal(rgba.begin(), rgba.end(), image.pixels.end() - 4);
        };
        const struct { const char* folder; std::uint32_t layer, legacy; } densities[] = {{"mdpi", 108, 48}, {"hdpi", 162, 72}, {"xhdpi", 216, 96}, {"xxhdpi", 324, 144}, {"xxxhdpi", 432, 192}};
        for (const auto& d : densities) {
            const std::string folder = std::string("res/mipmap-") + d.folder + "/";
            JAGE_CHECK(is(folder + "ic_launcher_foreground.png", d.layer, {200, 30, 30, 255}));
            JAGE_CHECK(is(folder + "ic_launcher_background.png", d.layer, {30, 60, 200, 255}));
            JAGE_CHECK(is(folder + "ic_launcher_monochrome.png", d.layer, {255, 255, 255, 200}));
            jage::assets::Image legacy;
            std::string reason;
            bytes.clear();
            JAGE_CHECK(apk.read(folder + "ic_launcher.png", bytes) && jage::assets::decode_image(bytes, legacy, reason) && legacy.width == d.legacy);
        }
        std::vector<std::uint8_t> one, again;
        JAGE_CHECK(p::read_file(first.app, one) && p::read_file(twin.app, again) && one == again);
    }
    if (built_colour) {
        a::ApkTree apk;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(apk.open(coloured.app, "", error));
        const auto read = [&](const std::string& name) { bytes.clear(); return apk.read(name, bytes) ? std::string(bytes.begin(), bytes.end()) : std::string("<missing " + name + ">"); };
        JAGE_CHECK(has(read("res/mipmap-anydpi-v26/ic_launcher.xml"), "<background android:drawable=\"@color/ic_launcher_background\"/>"));
        JAGE_CHECK(has(read("res/values/ic_launcher_background.xml"), "<color name=\"ic_launcher_background\">#FF1A73E8</color>"));
        const std::vector<std::string> names = apk.names();
        JAGE_CHECK(std::none_of(names.begin(), names.end(), [](const std::string& n) { return has(n, "ic_launcher_background.png"); }) && std::any_of(names.begin(), names.end(), [](const std::string& n) { return has(n, "ic_launcher_foreground.png"); }));
    }
    // the layers come in pairs, a colour is a colour, and only the background takes one
    a::ApkSettings apk_settings;
    b::AppSettings app;
    const auto refused = [&](std::string_view player) {
        error.clear();
        return !(b::read_app_settings(parse("{\"player\":" + std::string(player) + "}"), "x", app, error) && a::read_apk_settings(parse("{}"), app, 0, false, apk_settings, error));
    };
    JAGE_CHECK(refused(R"({"android_icon_foreground":"a.png"})") && has(error, "player.android_icon_background is not set"));
    JAGE_CHECK(refused(R"({"android_icon_background":"#102030"})") && has(error, "player.android_icon_foreground is not set"));
    JAGE_CHECK(refused(R"({"android_icon_monochrome":"m.png"})") && has(error, "player.android_icon_foreground is not set"));
    JAGE_CHECK(refused(R"({"android_icon_foreground":"a.png","android_icon_background":"#12345"})") && has(error, "player.android_icon_background #12345 is no colour"));
    JAGE_CHECK(refused(R"({"android_icon_foreground":"#102030","android_icon_background":"#102030"})") && has(error, "player.android_icon_foreground #102030 is a colour: only the background takes a colour"));
    JAGE_CHECK(refused(R"({"android_icon_foreground":"../a.png","android_icon_background":"#102030"})") && has(error, "not a path inside the project"));
    JAGE_CHECK(!refused(R"({"android_icon_foreground":"a.png","android_icon_background":"#102030"})") && !refused("{}"));
    (void)p::remove_directory(f.dir);
}

// The resource stand-in of aapt2 refuses a compile call without --zip or -o before it makes or copies anything.
JAGE_TEST(android, the_aapt2_stand_in_refuses_a_compile_without_its_zip_or_output) {
    const jage::test::TempDir sandbox("android-stand-in-guard");
    const std::string aapt2 = sandbox.child("aapt2"), bin = sandbox.child("bin"), calls = sandbox.child("cp-calls.txt"), from = sandbox.child("res.zip");
    JAGE_CHECK(p::write_text(aapt2, std::string("#!/bin/sh\nset -eu\n") + kAapt2ResourceStandIn) && ::chmod(aapt2.c_str(), 0755) == 0);
    // a cp of the sandbox's own records its call, so even an unguarded stand-in copies nothing
    JAGE_CHECK(p::create_directories(bin) && p::write_file(from, archive_fixture::zip_of({{"res/drawable/icon.xml", archive_fixture::bytes_of("<x/>")}})));
    JAGE_CHECK(p::write_text(p::join(bin, "cp"), "#!/bin/sh\nset -eu\necho \"$*\" >> '" + calls + "'\n") && ::chmod(p::join(bin, "cp").c_str(), 0755) == 0);
    const std::vector<std::pair<std::string, std::string>> env = {{"PATH", bin + ":/usr/bin:/bin"}};
    const auto run = [&](std::vector<std::string_view> args) {
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, aapt2, args, r, sandbox.path(), env));
        return r.exit_code;
    };
    const std::string given = sandbox.child("given.flat");
    JAGE_CHECK(run({"compile", "--zip", from, "-o", given}) == 0);
    std::string recorded;
    const std::string first = "-R " + given + ".x/res/. " + given + ".d/\n";
    const bool shadowed = p::read_text(calls, recorded) && recorded == first;
    JAGE_CHECK(shadowed);
    if (!shadowed) return;
    std::vector<p::FileInfo> before, after;
    JAGE_CHECK(p::list_directory(sandbox.path(), before));
    const std::string out = sandbox.child("missing.flat");
    JAGE_CHECK(run({"compile", "-o", out}) != 0);
    JAGE_CHECK(run({"compile", "--zip", "", "-o", out}) != 0);
    JAGE_CHECK(run({"compile", "--zip", from}) != 0);
    JAGE_CHECK(run({"compile", "--zip", from, "-o", ""}) != 0);
    JAGE_CHECK(p::list_directory(sandbox.path(), after) && after.size() == before.size() && !p::exists(out) && !p::exists(out + ".d"));
    JAGE_CHECK(p::read_text(calls, recorded) && recorded == first);
}

// The dex stamp holds every project file's hash: an unchanged project skips javac and d8, an edited source runs both again.
JAGE_TEST(android, an_edited_project_source_compiles_again) {
    const Fixture f = make_fixture("android-java-stamp");
    const auto script = [&](const char* name, const std::string& body) {
        const std::string path = p::join(f.dir, name);
        JAGE_CHECK(p::write_text(path, "#!/bin/sh\nset -eu\n" + body) && ::chmod(path.c_str(), 0755) == 0);
        return path;
    };
    const std::string log = p::join(f.dir, "javac.log");
    a::ApkJob job;
    job.tools.aapt2 = script("aapt2", "exit 0\n");
    job.tools.javac = script("javac", "echo javac >> '" + log + "'\nexit 0\n");
    job.tools.java = script("java", "while [ $# -gt 0 ]; do if [ \"$1\" = --output ]; then out=$2; fi; shift; done\necho dex > \"${out:?}/classes.dex\"\necho d8 >> '" + log + "'\nexit 0\n");
    job.tools.zipalign = script("zipalign", "exit 1\n");
    job.settings.package = "com.example.game";
    job.settings.java.sources = {"android/java/com/example/game/Kit.java"};
    const std::string source = p::join(f.project, job.settings.java.sources[0]);
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(source))) && p::write_text(source, "package com.example.game;\nclass Kit {}\n"));
    job.project = f.project;
    job.out = f.out;
    job.apk_name = "x.apk";
    std::string error;
    JAGE_CHECK(b::read_app_settings(parse("{}"), "x", job.app, error));
    const auto tool_runs = [&] {
        a::PackageInputs prepared;
        a::ApkResult r;
        std::string e, text;
        JAGE_CHECK(a::prepare_package(job, prepared, e) && !a::package_apk(job, prepared, r, e) && has(e, "zipalign"));
        (void)p::read_text(log, text);
        return std::count(text.begin(), text.end(), '\n');
    };
    JAGE_CHECK(tool_runs() == 2);
    JAGE_CHECK(tool_runs() == 2);
    JAGE_CHECK(p::write_text(source, "package com.example.game;\nclass Kit { int x; }\n"));
    JAGE_CHECK(tool_runs() == 4);
}

JAGE_TEST(android, package_stage_uses_prepared_entries_without_restarting_tools) {
    const Fixture f = make_fixture("android-prepared-package");
    const std::string calls = p::join(f.dir, "tools.log");
    const auto script = [&](const char* name, const std::string& body) {
        const std::string path = p::join(f.dir, name);
        JAGE_CHECK(p::write_text(path, "#!/bin/sh\nset -eu\n" + body) && ::chmod(path.c_str(), 0755) == 0);
        return path;
    };
    a::ApkJob job;
    job.tools.aapt2 = script("aapt2", "echo aapt2 >> '" + calls + "'\nexit 0\n");
    job.tools.javac = script("javac", "echo javac >> '" + calls + "'\nexit 0\n");
    job.tools.java = script("java", "while [ $# -gt 0 ]; do if [ \"$1\" = --output ]; then out=$2; fi; shift; done\necho dex > \"${out:?}/classes.dex\"\necho d8 >> '" + calls + "'\n");
    job.tools.zipalign = script("zipalign", "echo zipalign >> '" + calls + "'\nexit 1\n");
    job.settings.package = "com.example.game";
    job.project = f.project;
    job.out = f.out;
    job.apk_name = "x.apk";
    std::string error;
    JAGE_CHECK(b::read_app_settings(parse("{}"), "x", job.app, error));
    a::PackageInputs prepared;
    JAGE_CHECK(a::prepare_package(job, prepared, error));
    JAGE_CHECK(prepared.dex_files == 1 && prepared.assets == 1 && !prepared.link_inputs.empty());
    JAGE_CHECK(std::ranges::any_of(prepared.entries, [](const a::ZipEntry& e) { return e.name == "classes.dex"; }));
    JAGE_CHECK(std::ranges::any_of(prepared.entries, [](const a::ZipEntry& e) { return e.name == "assets/jage-assets.idx"; }));
    std::string before, after;
    JAGE_CHECK(p::read_text(calls, before) && has(before, "aapt2\n") && has(before, "javac\n") && has(before, "d8\n"));
    a::ApkResult packed;
    JAGE_CHECK(!a::package_apk(job, prepared, packed, error) && has(error, "zipalign"));
    JAGE_CHECK(p::read_text(calls, after) && after == before + "zipalign\n");
}
#endif

// Acceptance: player.android_abis defaults to arm64-v8a and armeabi-v7a, validates via app.set, and refuses empty/unknown/duplicate entries.
JAGE_TEST(android, android_abis_setting_defaults_to_both_abis_and_refuses_unknown_or_duplicate) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    std::string error;
    const auto fields = b::app_setting_fields();
    JAGE_CHECK(std::find(fields.begin(), fields.end(), "android_abis") != fields.end());
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.android_abis.empty());
    const j::Value json = b::app_settings_json(app);
    const j::Value* abis = json.find("android_abis");
    JAGE_CHECK(abis != nullptr && abis->type() == j::Type::Array && abis->as_array().size() == 2 && abis->as_array()[0].as_string() == "arm64-v8a" && abis->as_array()[1].as_string() == "armeabi-v7a");
    JAGE_CHECK(b::set_app_setting(settings, "android_abis", parse(R"(["arm64-v8a"])"), error) && b::read_app_settings(settings, "Game", app, error) && app.android_abis == std::vector<std::string>{"arm64-v8a"});
    JAGE_CHECK(!b::set_app_setting(settings, "android_abis", parse("[]"), error) && has(error, "empty"));
    JAGE_CHECK(!b::set_app_setting(settings, "android_abis", parse(R"(["x86_64"])"), error) && has(error, "arm64-v8a and armeabi-v7a"));
    JAGE_CHECK(!b::set_app_setting(settings, "android_abis", parse(R"(["arm64-v8a", "arm64-v8a"])"), error) && has(error, "twice"));
    JAGE_CHECK(!b::set_app_setting(settings, "android_abis", j::Value("arm64-v8a"), error) && has(error, "list of Android ABIs"));
    JAGE_CHECK(b::set_app_setting(settings, "android_abis", j::Value(), error) && settings.find("player")->find("android_abis") == nullptr);
}

// Acceptance: elf_abi classifies arm64-v8a and armeabi-v7a shared objects and refuses other machines, executables and non-ELF bytes.
JAGE_TEST(android, elf_abi_classifies_arm64_and_arm32_and_refuses_other_machines) {
    std::string abi, error;
    JAGE_CHECK(a::elf_abi(elf(183, 0x4000), abi, error) && abi == "arm64-v8a");
    JAGE_CHECK(a::elf_abi(elf32(), abi, error) && abi == "armeabi-v7a");
    JAGE_CHECK(!a::elf_abi(elf(62, 0x4000), abi, error) && has(error, "x86-64"));
    JAGE_CHECK(!a::elf_abi(std::vector<std::uint8_t>{'n', 'o', 'p', 'e'}, abi, error) && has(error, "not an ELF"));
    std::vector<std::uint8_t> exe = elf32();
    exe[16] = 2;
    JAGE_CHECK(!a::elf_abi(exe, abi, error) && has(error, "not a shared object"));
}

// Acceptance: multi-ABI builds refuse a missing ABI runtime, extra ABI runtime, duplicate ABI runtime, missing ABI native library, and missing ABI module before writing --out.
JAGE_TEST(android, multi_abi_refuses_missing_runtime_module_or_native_library) {
    const Fixture f = make_fixture("android-multi-abi-refused");
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    for (const char* t : {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"}) JAGE_CHECK(p::write_text(p::join(tools, b::host_platform() == "windows" && std::string(t).find('.') == std::string::npos ? std::string(t) + ".exe" : t), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    for (const char* t : {"java", "javac", "keytool"}) JAGE_CHECK(p::write_text(p::join(jdk, std::string("bin/") + t + (b::host_platform() == "windows" ? ".exe" : "")), "stand-in"));
    b::BuildResult r;
    std::string error;
    // 1. Missing armeabi-v7a runtime when player.android_abis defaults to both ABIs
    {
        b::BuildOptions o = android_options(f);
        o.runtimes = {f.runtime};
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "no Android runtime for armeabi-v7a") && !p::exists(f.out));
    }
    // 2. Duplicate ABI runtime
    {
        b::BuildOptions o = android_options(f);
        o.runtimes = {f.runtime, f.runtime};
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "two Android runtimes were given for ABI arm64-v8a") && !p::exists(f.out));
    }
    // 3. Extra ABI runtime when project sets player.android_abis to arm64-v8a only
    {
        std::string proj_text;
        JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), proj_text));
        j::Value proj = parse(proj_text);
        JAGE_CHECK(b::set_app_setting(*proj.find("settings"), "android_abis", parse(R"(["arm64-v8a"])"), error));
        JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(proj) + "\n"));
        b::BuildOptions o = android_options(f);
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "which player.android_abis does not list") && !p::exists(f.out));
        // Restore default two ABIs
        JAGE_CHECK(b::set_app_setting(*proj.find("settings"), "android_abis", j::Value(), error));
        JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(proj) + "\n"));
    }
    // 4. Native library parity: arm64-v8a given without armeabi-v7a
    {
        JAGE_CHECK(p::create_directories(p::join(f.project, "native/arm64-v8a")) && p::write_file(p::join(f.project, "native/arm64-v8a/libplug.so"), elf(183, 0x4000)));
        std::string proj_text;
        JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), proj_text));
        j::Value proj = parse(proj_text);
        proj.find("settings")->find("player")->set("native_libraries", parse(R"({"arm64-v8a": ["native/arm64-v8a/libplug.so"]})"));
        JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(proj) + "\n"));
        b::BuildOptions o = android_options(f);
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "libplug.so has no library for Android ABI armeabi-v7a") && !p::exists(f.out));
        proj.find("settings")->find("player")->set("native_libraries", j::Value());
        JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(proj) + "\n"));
    }
    // 5. Module parity: arm64-v8a module given without armeabi-v7a module
    {
        const std::string mod64 = p::join(f.dir, "arm64/libgame.so");
        JAGE_CHECK(p::create_directories(p::join(f.dir, "arm64")) && p::write_file(mod64, elf(183, 0x4000)));
        b::BuildOptions o = android_options(f);
        o.modules = {mod64};
        o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
        JAGE_CHECK(!b::build_project(o, r, error) && has(error, "module libgame.so has no binary for Android ABI armeabi-v7a") && !p::exists(f.out));
    }
    (void)p::remove_directory(f.dir);
}

// A project library named like a library of the runtime in another case is refused, whatever the file system the APK's tree is staged on.
JAGE_TEST(android, a_project_library_named_like_a_runtime_library_in_another_case_is_refused) {
    const Fixture f = make_fixture("android-library-case");
    const std::string sdk = p::join(f.dir, "sdk"), tools = p::join(sdk, "build-tools/36.0.0"), jdk = p::join(f.dir, "jdk");
    JAGE_CHECK(p::create_directories(p::join(tools, "lib")) && p::create_directories(p::join(sdk, "platforms/android-36")) && p::create_directories(p::join(jdk, "bin")));
    for (const char* t : {"aapt2", "zipalign", "lib/d8.jar", "lib/apksigner.jar"}) JAGE_CHECK(p::write_text(p::join(tools, b::host_platform() == "windows" && std::string(t).find('.') == std::string::npos ? std::string(t) + ".exe" : t), "stand-in"));
    JAGE_CHECK(p::write_text(p::join(sdk, "platforms/android-36/android.jar"), "stand-in"));
    for (const char* t : {"java", "javac", "keytool"}) JAGE_CHECK(p::write_text(p::join(jdk, std::string("bin/") + t + (b::host_platform() == "windows" ? ".exe" : "")), "stand-in"));
    for (const std::string& rt : {f.runtime, f.runtime32}) JAGE_CHECK(p::write_text(p::join(rt, "libextra.so"), "stand-in runtime library"));
    JAGE_CHECK(p::create_directories(p::join(f.project, "native/arm64-v8a")) && p::write_file(p::join(f.project, "native/arm64-v8a/libExtra.so"), elf(183, 0x4000)));
    JAGE_CHECK(p::create_directories(p::join(f.project, "native/armeabi-v7a")) && p::write_file(p::join(f.project, "native/armeabi-v7a/libExtra.so"), elf32()));
    std::string text, error;
    JAGE_CHECK(p::read_text(p::join(f.project, "project.json"), text));
    j::Value proj = parse(text);
    if (proj.find("settings")->find("player") == nullptr) proj.find("settings")->set("player", j::Value(j::Object{}));
    proj.find("settings")->find("player")->set("native_libraries", parse(R"({"arm64-v8a": ["native/arm64-v8a/libExtra.so"], "armeabi-v7a": ["native/armeabi-v7a/libExtra.so"]})"));
    JAGE_CHECK(p::write_text(p::join(f.project, "project.json"), j::write(proj) + "\n"));
    b::BuildOptions o = android_options(f);
    o.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
    b::BuildResult r;
    const bool built = b::build_project(o, r, error);
    if (built || !has(error, "player.native_libraries: libExtra.so is the name of a library the build packs itself")) std::printf("    %s\n", built ? "built" : error.c_str());
    JAGE_CHECK(!built && has(error, "player.native_libraries: libExtra.so is the name of a library the build packs itself") && !p::exists(p::join(f.out, "manifest.json")));
    (void)p::remove_directory(f.dir);
}

// Acceptance: verify_package checks every ABI in a two-ABI APK (including 16 KiB zip offsets and tamper detection on armeabi-v7a),
// while on-device Content mounts only the running ABI and skips the other ABI's libraries cleanly.
JAGE_TEST(android, multi_abi_verify_package_and_on_device_content) {
    const jage::test::TempDir tmp("android-multi-abi-verify", false);
    const std::string& dir = tmp.path();
    JAGE_CHECK(p::create_directories(dir));
    const b::SigningKey key = b::SigningKey::development();
    const std::vector<std::uint8_t> player64 = elf(183, 0x4000);
    const std::vector<std::uint8_t> player32 = elf32();
    const std::vector<std::uint8_t> mod64 = elf(183, 0x4000);
    const std::vector<std::uint8_t> mod32 = elf32();
    const std::vector<std::uint8_t> game64 = elf(183, 0x4000);
    const std::vector<std::uint8_t> game32 = elf32();
    const std::string player_json = "{\"manifest\":\"manifest.json\"}\n";
    const std::vector<std::uint8_t> pj_bytes(player_json.begin(), player_json.end());
    struct Entry { std::string path, cls; std::vector<std::uint8_t> bytes; };
    std::vector<Entry> listed = {
        {"../lib/arm64-v8a/libJageGame.so", "code", game64},
        {"../lib/arm64-v8a/libmod.so", "code", mod64},
        {"../lib/arm64-v8a/libjage_player.so", "runtime", player64},
        {"../lib/armeabi-v7a/libJageGame.so", "code", game32},
        {"../lib/armeabi-v7a/libmod.so", "code", mod32},
        {"../lib/armeabi-v7a/libjage_player.so", "runtime", player32},
        {"player.json", "meta", pj_bytes},
    };
    auto class_hash = [&](std::string_view cls) {
        jage::core::Sha256Stream s;
        for (const Entry& e : listed) {
            if (e.cls != cls) continue;
            s.update(e.path);
            s.update(std::string_view("\t"));
            s.update(jage::core::sha256(e.bytes).hex());
            s.update(std::string_view("\n"));
        }
        return s.finish().hex();
    };
    j::Array files_arr;
    for (const Entry& e : listed) {
        files_arr.emplace_back(j::Object{{"path", j::Value(e.path)}, {"class", j::Value(e.cls)}, {"size", j::Value(static_cast<std::uint64_t>(e.bytes.size()))}, {"hash", j::Value(jage::core::sha256(e.bytes).hex())}});
    }
    j::Object identity{{"build", j::Value("")}, {"project", j::Value("Test")}, {"product", j::Value("Test")}, {"version", j::Value("1.0")}, {"platform", j::Value("android")}, {"profile", j::Value("desktop")}, {"engine", j::Value("0.1.0+test")},
                       {"runtime", j::Value(class_hash("runtime"))}, {"code", j::Value(class_hash("code"))}, {"content", j::Value(class_hash("content"))}, {"layout", j::Value(std::string(64, '0'))}, {"sequence", j::Value(std::int64_t{1})}};
    j::Object player_obj{{"project", j::Value("content")}, {"assemblies", j::Value(j::Array{})},
                         {"modules", j::Value(j::Array{j::Value("../lib/arm64-v8a/libmod.so"), j::Value("../lib/armeabi-v7a/libmod.so")})},
                         {"game", j::Value("../lib/arm64-v8a/libJageGame.so")},
                         {"games", j::Value(j::Object{{"arm64-v8a", j::Value("../lib/arm64-v8a/libJageGame.so")}, {"armeabi-v7a", j::Value("../lib/armeabi-v7a/libJageGame.so")}})},
                         {"game_patch", j::Value("")}, {"game_hash", j::Value("")}, {"code", j::Value("")}, {"profile", j::Value("desktop")}, {"family", j::Value("mobile")}};
    j::Value manifest(j::Object{{"format", j::Value("jage-build")}, {"version", j::Value(b::kManifestVersion)}, {"identity", j::Value(std::move(identity))}, {"signing", j::Value("development")},
                                {"chunk", j::Value(std::int64_t{65536})}, {"player", j::Value(std::move(player_obj))}, {"files", j::Value(std::move(files_arr))},
                                {"packs", j::Value(j::Array{})}, {"content", j::Value(j::Array{})}, {"assets", j::Value(j::Array{})}});
    const std::string build_id = jage::core::sha256(j::write(manifest)).hex();
    manifest.find("identity")->set("build", j::Value(build_id));
    const std::string manifest_text = j::write(manifest) + "\n";
    const std::vector<std::uint8_t> manifest_bytes(manifest_text.begin(), manifest_text.end());
    const std::string sig_text = key.sign_hex(manifest_bytes) + "\n";
    const std::vector<std::uint8_t> sig_bytes(sig_text.begin(), sig_text.end());
    // Write a deterministic zip with 16 KiB alignment padding before every stored .so entry.
    auto make_aligned_apk = [&](const std::string& path, const std::vector<a::ZipEntry>& lib_entries) {
        std::vector<a::ZipEntry> entries;
        std::size_t cursor = 0;
        auto push_entry = [&](a::ZipEntry ze) {
            cursor += 30 + ze.name.size() + ze.data.size();
            entries.push_back(std::move(ze));
        };
        for (std::size_t idx = 0; idx < lib_entries.size(); ++idx) {
            const std::size_t header = 30 + lib_entries[idx].name.size();
            const std::size_t mod = (cursor + header) % a::kLibraryAlignment;
            if (mod != 0) {
                const std::string pad_name = "assets/pad" + std::to_string(idx);
                const std::size_t pad_hdr = 30 + pad_name.size();
                const std::size_t need = (a::kLibraryAlignment - ((cursor + pad_hdr + header) % a::kLibraryAlignment)) % a::kLibraryAlignment;
                push_entry(a::ZipEntry{pad_name, std::vector<std::uint8_t>(need, 0), false});
            }
            push_entry(lib_entries[idx]);
        }
        push_entry(a::ZipEntry{"assets/manifest.json", manifest_bytes, false});
        push_entry(a::ZipEntry{"assets/manifest.sig", sig_bytes, false});
        push_entry(a::ZipEntry{"assets/player.json", pj_bytes, false});
        std::vector<std::uint8_t> zip;
        std::string err;
        JAGE_CHECK(a::write_zip(entries, zip, err) && p::write_file(path, zip));
    };
    const std::vector<a::ZipEntry> good_libs = {
        {"lib/arm64-v8a/libJageGame.so", game64, false},
        {"lib/arm64-v8a/libmod.so", mod64, false},
        {"lib/arm64-v8a/libjage_player.so", player64, false},
        {"lib/armeabi-v7a/libJageGame.so", game32, false},
        {"lib/armeabi-v7a/libmod.so", mod32, false},
        {"lib/armeabi-v7a/libjage_player.so", player32, false},
    };
    const std::string apk = p::join(dir, "good.apk");
    make_aligned_apk(apk, good_libs);
    b::VerifyReport rep;
    std::string error;
    JAGE_CHECK(a::verify_package(apk, key.public_hex(), rep, error) && rep.mismatches.empty());
    // Tampering with armeabi-v7a fails verify_package
    std::vector<a::ZipEntry> tampered_libs = good_libs;
    tampered_libs[5].data.back() ^= 0xFFu;
    const std::string tampered = p::join(dir, "tampered.apk");
    make_aligned_apk(tampered, tampered_libs);
    JAGE_CHECK(a::verify_package(tampered, key.public_hex(), rep, error) && !rep.mismatches.empty() && has(rep.mismatches[0], "../lib/armeabi-v7a/libjage_player.so"));
    // Missing armeabi-v7a library fails verify_package
    std::vector<a::ZipEntry> missing_libs(good_libs.begin(), good_libs.begin() + 5);
    const std::string missing_apk = p::join(dir, "missing.apk");
    make_aligned_apk(missing_apk, missing_libs);
    JAGE_CHECK(a::verify_package(missing_apk, key.public_hex(), rep, error) && !rep.mismatches.empty() && has(rep.mismatches[0], "../lib/armeabi-v7a/libjage_player.so"));
    // On-device Content mounts lib/<kAbi>/ flat and skips the other ABI's libraries cleanly
    auto assets_tree = std::make_shared<a::ApkTree>();
    JAGE_CHECK(assets_tree->open(apk, "assets/", error));
    const p::PackageRoots before = p::package_roots();
    const std::string mount_root = p::normalize(p::join(dir, "device-mount"));
    const p::PackageRoots device_roots{p::join(mount_root, "assets"), p::join(mount_root, "lib"), apk};
    p::mount(device_roots.layout, assets_tree);
    p::set_package_roots(device_roots);
    JAGE_CHECK(a::mount_package_libraries(error));
    {
        b::Content content;
        b::GameSetup setup;
        JAGE_CHECK(content.open_game(device_roots.layout, key.public_hex(), p::join(dir, "state"), setup, error));
        JAGE_CHECK(setup.modules.size() == 1 && setup.modules[0] == "libmod.so");
        JAGE_CHECK(setup.game_library == "libJageGame.so");
        JAGE_CHECK(content.verify_rest(0, error));
    }
    p::set_package_roots(before);
    p::unmount(device_roots.libraries);
    p::unmount(device_roots.layout);
}

JAGE_TEST(android, mismatched_runtime_commits_are_refused_before_building) {
    const jage::test::TempDir temp("android-commit-mismatch", false);
    const std::string dir = temp.path();
    const std::string proj = p::join(dir, "proj"), out = p::join(dir, "out");
    const std::string rt64 = p::join(dir, "rt64"), rt32 = p::join(dir, "rt32");
    const std::string sdk = p::join(dir, "sdk"), jdk = p::join(dir, "jdk");
    const std::string exe = b::host_platform() == "windows" ? ".exe" : "";
    JAGE_CHECK(p::create_directories(proj) && p::create_directories(rt64) && p::create_directories(rt32));
    JAGE_CHECK(p::create_directories(p::join(sdk, "build-tools/" + std::string(a::kBuildTools) + "/lib")));
    JAGE_CHECK(p::create_directories(p::join(sdk, "platforms/" + std::string(a::kPlatform))));
    JAGE_CHECK(p::create_directories(p::join(jdk, "bin")));
    for (const std::string& f : {p::join(sdk, "build-tools/" + std::string(a::kBuildTools) + "/aapt2" + exe),
                                 p::join(sdk, "build-tools/" + std::string(a::kBuildTools) + "/zipalign" + exe),
                                 p::join(sdk, "build-tools/" + std::string(a::kBuildTools) + "/lib/d8.jar"),
                                 p::join(sdk, "build-tools/" + std::string(a::kBuildTools) + "/lib/apksigner.jar"),
                                 p::join(sdk, "platforms/" + std::string(a::kPlatform) + "/android.jar"),
                                 p::join(jdk, "bin/java" + exe), p::join(jdk, "bin/javac" + exe), p::join(jdk, "bin/keytool" + exe)}) {
        JAGE_CHECK(p::write_text(f, "stub"));
    }
    JAGE_CHECK(p::write_text(p::join(proj, "project.json"), "{\"name\":\"T\",\"version\":1,\"settings\":{}}\n"));
    JAGE_CHECK(p::write_text(p::join(rt64, "runtime.json"),
                             "{\"platform\":\"android\",\"abi\":\"arm64-v8a\",\"family\":\"mobile\",\"graphics\":\"none\",\"version\":\"0.1.0\",\"commit\":\"aaaaaaaaaaaa\"}\n"));
    JAGE_CHECK(p::write_text(p::join(rt64, "libjage_player.so"), "p64"));
    JAGE_CHECK(p::write_text(p::join(rt32, "runtime.json"),
                             "{\"platform\":\"android\",\"abi\":\"armeabi-v7a\",\"family\":\"mobile\",\"graphics\":\"none\",\"version\":\"0.1.0\",\"commit\":\"bbbbbbbbbbbb\"}\n"));
    JAGE_CHECK(p::write_text(p::join(rt32, "libjage_player.so"), "p32"));
    b::BuildOptions bo;
    bo.project = proj;
    bo.platform = "android";
    bo.out = out;
    bo.runtimes = {rt64, rt32};
    bo.exporter_options = {{"sdk", sdk}, {"jdk", jdk}};
    b::BuildResult res;
    std::string error;
    JAGE_CHECK(!b::build_project(bo, res, error) && has(error, "different engine commits or versions") && !p::exists(out));
}

// Acceptance: the bundle's config keeps both ABIs' libraries in the base APK, stored and 16 KB aligned, and what the APK stores stays stored.
JAGE_TEST(android, the_bundle_config_keeps_libraries_in_the_base_apk_stored_and_16k_aligned) {
    const std::vector<std::string> stored = {"assets/packs/base.jagepack", "res/mipmap-hdpi/ic_launcher.png", "assets/odd[1]*.png"};
    const j::Value config = parse(a::bundle_config_json(stored));
    const j::Value* split = config.find("optimizations") != nullptr ? config.find("optimizations")->find("splitsConfig") : nullptr;
    const j::Value* dimensions = split != nullptr ? split->find("splitDimension") : nullptr;
    JAGE_CHECK(dimensions != nullptr && dimensions->as_array().size() == 1 && dimensions->as_array()[0].find("value")->as_string() == "ABI" && dimensions->as_array()[0].find("negate")->as_bool());
    const j::Value* native = config.find("optimizations")->find("uncompressNativeLibraries");
    JAGE_CHECK(native != nullptr && native->find("enabled")->as_bool() && native->find("alignment")->as_string() == "PAGE_ALIGNMENT_16K");
    const j::Value* globs = config.find("compression") != nullptr ? config.find("compression")->find("uncompressedGlob") : nullptr;
    JAGE_CHECK(globs != nullptr && globs->as_array().size() == 3 && globs->as_array()[0].as_string() == "assets/packs/base.jagepack" &&
               globs->as_array()[2].as_string() == "assets/odd\\[1\\]\\*.png");
    JAGE_CHECK(a::stored_entry("assets/packs/base.jagepack") && a::stored_entry("res/mipmap-hdpi/ic_launcher.png") && !a::stored_entry("assets/manifest.json"));
}

namespace {

std::vector<b::ZipEntry> bundle_assets(std::initializer_list<std::pair<const char*, std::size_t>> files) {
    std::vector<b::ZipEntry> out;
    for (const auto& [name, size] : files) out.push_back(b::ZipEntry{name, std::vector<std::uint8_t>(size, 0x5A), false});
    return out;
}

}  // namespace

// Acceptance: packs stay in the base module until it passes Google Play's limit; then, or with player.android_asset_packs, they leave.
JAGE_TEST(android, packs_stay_in_the_base_module_until_its_size_passes_the_limit) {
    const std::vector<b::ZipEntry> assets = bundle_assets({{"assets/manifest.json", 10}, {"assets/packs/a.jagepack", 40}, {"assets/packs/b.jagepack", 30}, {"assets/jage-assets.idx", 5}});
    a::BundleLimits limits;
    limits.base = 100;
    limits.asset_pack = 60;
    std::vector<a::BundleModule> modules;
    std::string error;
    JAGE_CHECK(a::plan_bundle_modules(assets, 15, false, limits, modules, error) && modules.size() == 1 && modules[0].name == "base" && modules[0].assets.size() == 4 && modules[0].raw == 100);
    JAGE_CHECK((a::plan_bundle_modules(assets, 16, false, limits, modules, error) && modules.size() == 3 && modules[0].assets == std::vector<std::size_t>{0, 3} && modules[0].raw == 31));
    JAGE_CHECK((modules[1].name == "jage_packs" && modules[1].assets == std::vector<std::size_t>{1} && modules[2].name == "jage_packs_2" && modules[2].assets == std::vector<std::size_t>{2}));
    JAGE_CHECK(a::plan_bundle_modules(assets, 0, true, limits, modules, error) && modules.size() == 3 && modules[0].raw == 15);
}

// Acceptance: packs fill asset packs in name order, and every limit of Google Play is refused with the size and the limit.
JAGE_TEST(android, asset_packs_fill_in_name_order_and_plays_limits_are_refused_by_name) {
    a::BundleLimits limits;
    limits.base = 1000;
    limits.asset_pack = 50;
    std::vector<a::BundleModule> modules;
    std::string error;
    const std::vector<b::ZipEntry> fill = bundle_assets({{"assets/packs/c.jagepack", 20}, {"assets/packs/a.jagepack", 20}, {"assets/packs/b.jagepack", 20}, {"assets/packs/sub/d.jagepack", 5}});
    JAGE_CHECK((a::plan_bundle_modules(fill, 0, true, limits, modules, error) && modules.size() == 3 && modules[1].assets == std::vector<std::size_t>{1, 2} && modules[2].assets == std::vector<std::size_t>{0}));
    JAGE_CHECK((modules[0].assets == std::vector<std::size_t>{3}));
    JAGE_CHECK(!a::plan_bundle_modules(bundle_assets({{"assets/packs/big.jagepack", 51}}), 0, true, limits, modules, error) && has(error, "assets/packs/big.jagepack") && has(error, "split it in packs.json"));
    limits.asset_packs = 1;
    JAGE_CHECK(!a::plan_bundle_modules(fill, 0, true, limits, modules, error) && has(error, "more than Google Play's 1 asset packs"));
    limits.asset_packs = 100;
    limits.install_time = 60;
    JAGE_CHECK(!a::plan_bundle_modules(fill, 1, true, limits, modules, error) && has(error, "install-time asset packs together"));
    limits.install_time = 4'000'000'000;
    limits.base = 10;
    JAGE_CHECK(!a::plan_bundle_modules(bundle_assets({{"assets/loose.bin", 11}}), 0, false, limits, modules, error) && has(error, "without any pack") && has(error, "base module"));
}

// Acceptance: an asset pack's manifest names the app, the split and install-time delivery.
JAGE_TEST(android, an_asset_pack_manifest_names_the_split_and_install_time_delivery) {
    a::ApkSettings s;
    s.package = "de.silentfuture.tablet";
    const std::string m = a::asset_pack_manifest_xml(s, "jage_packs_2");
    JAGE_CHECK(has(m, "package=\"de.silentfuture.tablet\" split=\"jage_packs_2\"") && has(m, "<dist:module dist:type=\"asset-pack\">") && has(m, "<dist:install-time/>") &&
               has(m, "<dist:fusing dist:include=\"true\"/>") && has(m, "xmlns:dist=\"http://schemas.android.com/apk/distribution\""));
}

// Acceptance: player.android_bundle, player.android_asset_packs and player.windows_10 are booleans, off unless set, written into the app's settings only when on.
JAGE_TEST(android, the_bundle_switch_and_the_project_key_are_booleans) {
    j::Value settings = parse("{}");
    b::AppSettings app;
    std::string error;
    const auto fields = b::app_setting_fields();
    for (const std::string_view key : {"android_bundle", "android_asset_packs", "windows_10"}) {
        JAGE_CHECK(std::find(fields.begin(), fields.end(), key) != fields.end());
        JAGE_CHECK(!b::set_app_setting(settings, key, j::Value("yes"), error) && has(error, "takes a boolean"));
        JAGE_CHECK(!b::read_app_settings(parse(std::string(R"({"player": {")") + std::string(key) + R"(": 1}})"), "Game", app, error) && has(error, "player." + std::string(key) + " is not a boolean"));
    }
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && !app.android_bundle && !app.android_asset_packs && b::app_settings_json(app).find("android_bundle") == nullptr);
    JAGE_CHECK(b::set_app_setting(settings, "android_bundle", j::Value(true), error) && b::set_app_setting(settings, "android_asset_packs", j::Value(true), error));
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.android_bundle && app.android_asset_packs && b::app_settings_json(app).find("android_asset_packs")->as_bool());
    JAGE_CHECK(b::set_app_setting(settings, "android_bundle", j::Value(), error) && settings.find("player")->find("android_bundle") == nullptr);
    JAGE_CHECK(!app.windows_10 && b::app_settings_json(app).find("windows_10") == nullptr && b::set_app_setting(settings, "windows_10", j::Value(true), error));
    JAGE_CHECK(b::read_app_settings(settings, "Game", app, error) && app.windows_10 && b::app_settings_json(app).find("windows_10")->as_bool());
}

// Acceptance: without bundletool, or with another file, the build names the pinned release and how to get it; a relative name is resolved against the
// working directory and comes back absolute, so the jar that runs in the bundle folder is the jar that was hashed; the module's part answers last.
JAGE_TEST(android, a_missing_other_or_relative_bundletool_is_named_or_made_absolute) {
    const jage::test::TempDir tmp("android-bundletool");
    std::string had;
    const bool set = p::get_env("JAGE_BUNDLETOOL", had);
    JAGE_CHECK(p::unset_env("JAGE_BUNDLETOOL"));
    std::string jar, missing;
    JAGE_CHECK(!a::find_bundletool("", "", jar, missing) && has(missing, "bundletool 1.18.3") && has(missing, "github.com/google/bundletool/releases/tag/1.18.3") && has(missing, "--bundletool <file>") &&
               has(missing, "jage engine module install android --part bundletool"));
    const std::string other = tmp.child("tools/other.jar");
    JAGE_CHECK(p::create_directories(tmp.child("tools")) && p::create_directories(tmp.child("work/out/apk-work/bundle")) && p::write_text(other, "not bundletool"));
    JAGE_CHECK(!a::find_bundletool(other, "", jar, missing) && has(missing, "is not bundletool 1.18.3") && has(missing, std::string(a::kBundletoolSha256)) && jar.empty());
    const std::string pin = jage::core::sha256(std::string_view("not bundletool")).hex();
    JAGE_CHECK(a::find_bundletool(other, "", jar, missing, pin) && jar == p::normalize(other));
    // relative names, with . and .. in them: read from the working directory and returned absolute, never left for the bundle folder to resolve
    const std::string cwd = p::current_directory(), real = p::canonical_path(other);
    JAGE_CHECK(p::set_current_directory(tmp.child("work")));
    for (const std::string_view name : {"../tools/other.jar", "out/apk-work/bundle/../../../../tools/other.jar", "./../tools/./other.jar"})
        JAGE_CHECK(a::find_bundletool(name, "", jar, missing, pin) && p::is_absolute(jar) && p::canonical_path(jar) == real);
    JAGE_CHECK(!a::find_bundletool("../../tools/other.jar", "", jar, missing, pin) && has(missing, "cannot be read") && jar.empty());
    JAGE_CHECK(p::set_env("JAGE_BUNDLETOOL", "../tools/other.jar") && a::find_bundletool("", "", jar, missing, pin) && p::is_absolute(jar) && p::canonical_path(jar) == real);
    JAGE_CHECK(p::set_current_directory(cwd));
    JAGE_CHECK(p::set_env("JAGE_BUNDLETOOL", other) && !a::find_bundletool("", "", jar, missing) && has(missing, "is not bundletool") && has(missing, "(JAGE_BUNDLETOOL)"));
    // the module's part bundletool, when neither the option nor the variable names one
    JAGE_CHECK(p::unset_env("JAGE_BUNDLETOOL"));
    const b::ToolPart* part = a::tool_part("bundletool");
    JAGE_CHECK(part != nullptr && part->on_request && part->version == a::kBundletool);
    if (part != nullptr) {
        const std::string tools = tmp.child("tool-home"), folder = b::tool_part_folder(tools, *part);
        JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, std::string(a::kBundletoolJar)), "not bundletool"));
        JAGE_CHECK(p::write_text(p::join(folder, std::string(b::kToolPartFile)), j::write(j::Value(j::Object{{"format", j::Value(b::kToolPartFormat)}, {"version", j::Value(std::int64_t{1})},
                                                                                                           {"id", j::Value("bundletool")}, {"part_version", j::Value(a::kBundletool)}, {"files", j::Value(1)}, {"bytes", j::Value(14)}}))));
        JAGE_CHECK(a::find_bundletool("", tools, jar, missing, pin) && jar == p::join(folder, std::string(a::kBundletoolJar)));
        JAGE_CHECK(!a::find_bundletool("", tools, jar, missing) && has(missing, "(the module's part bundletool) is not bundletool"));
    }
    JAGE_CHECK(set ? p::set_env("JAGE_BUNDLETOOL", had) : p::unset_env("JAGE_BUNDLETOOL"));
}

// Acceptance: --release with --bundle and no --keystore is refused before the build with exit 2 and names --keystore; with the keystore the build runs.
JAGE_TEST(android, a_release_bundle_without_the_upload_key_is_refused_with_exit_2) {
    const jage::core::Command* cmd = jage::core::find_command("build");
    JAGE_CHECK(cmd != nullptr);
    if (cmd == nullptr) return;
    const std::string_view refused[] = {"absent-project", "--platform", "android", "--out", "out", "--release", "--bundle"};
    JAGE_CHECK(cmd->fn(refused) == 2);
    const std::string_view keyed[] = {"absent-project", "--platform", "android", "--out", "out", "--release", "--bundle", "--keystore", "upload.p12"};
    JAGE_CHECK(cmd->fn(keyed) == 1);
    const std::string_view development[] = {"absent-project", "--platform", "android", "--out", "out", "--development", "--bundle"};
    JAGE_CHECK(cmd->fn(development) == 1);
    JAGE_CHECK(has(std::string(a::kReleaseBundleKey), "pass --keystore <file>"));
}

#if !defined(_WIN32)
// Acceptance: no child of the bundle step sees the signing seed or the keystore's password but the signer through its env: form, nor the JVM's option
// variables in bundletool and the signer; jarsigner runs Google's documented command in place of apksigner; a jar changed after its check never runs.
JAGE_TEST(android, the_bundle_steps_children_get_no_secret_and_jarsigner_signs_in_place_of_apksigner) {
    const jage::test::TempDir tmp("android-bundle-children");
    const std::string log = tmp.child("runs.txt"), seed(64, '7'), password = "upload-secret-4711";
    const auto script = [](const std::string& path, std::string_view body) { JAGE_CHECK(p::write_text(path, "#!/bin/sh\nset -eu\n" + std::string(body)) && ::chmod(path.c_str(), 0755) == 0); };
    const std::string dump = "{ echo \"run $(basename \"$0\") $*\"; env | grep -E '^(JAGE_BUILD_SIGNING_KEY|JAGE_TEST_UPLOAD_PASS|JAVA_TOOL_OPTIONS)=' || true; } >> '" + log + "'\n";
    a::ApkJob job;
    a::Tools& t = job.tools;
    t.aapt2 = tmp.child("aapt2");
    t.java = tmp.child("java");
    t.jarsigner = tmp.child("jarsigner");
    t.keytool = tmp.child("keytool");
    t.apksigner_jar = tmp.child("apksigner.jar");
    t.android_jar = tmp.child("android.jar");
    script(t.aapt2, dump + "while [ $# -gt 0 ]; do case \"$1\" in -o) o=$2;; --manifest) m=$2;; esac; shift; done; mkdir -p \"${o:?}\"; cp \"${m:?}\" \"${o:?}/AndroidManifest.xml\"; : > \"$o/resources.pb\"\n");
    script(t.java, dump + "case \" $* \" in *build-bundle*) python3 -c 'import zipfile; z = zipfile.ZipFile(\"bundle.aab\", \"w\"); z.writestr(\"BundleConfig.pb\", b\"c\"); "
                          "z.writestr(\"base/manifest/AndroidManifest.xml\", b\"m\"); z.close()';;\n"
                          "*) while [ $# -gt 0 ]; do case \"$1\" in --out) o=$2; shift;; esac; last=$1; shift; done; cp \"${last:?}\" \"${o:?}\";; esac\n");
    script(t.jarsigner, dump + "while [ $# -gt 0 ]; do case \"$1\" in -signedjar) o=$2; i=$3; shift 2;; esac; shift; done; cp \"${i:?}\" \"${o:?}\"\n");
    script(t.keytool, "exit 1\n");
    JAGE_CHECK(p::write_text(t.apksigner_jar, "stand-in") && p::write_text(t.android_jar, "stand-in"));
    const std::string bundletool = tmp.child("bundletool.jar");
    JAGE_CHECK(p::write_text(bundletool, "stand-in bundletool"));
    job.signing = a::Signing{tmp.child("upload.p12"), "upload", "JAGE_TEST_UPLOAD_PASS", ""};
    JAGE_CHECK(p::write_text(job.signing.keystore, "stand-in keystore"));
    t.environment = a::child_environment(job.signing);
    job.settings.package = "de.silentfuture.test";
    job.out = tmp.child("out");
    job.bundle = a::BundleJob{bundletool, "Game.aab", false, {}};
    job.bundle.sha256 = jage::core::sha256(std::string_view("stand-in bundletool")).hex();
    const std::string work = p::join(job.out, std::string(a::kWorkFolder));
    JAGE_CHECK(p::create_directories(work) && p::write_text(p::join(work, "AndroidManifest.xml"), "<manifest/>"));
    const std::vector<b::ZipEntry> apk = bundle_assets({{"classes.dex", 8}, {"lib/arm64-v8a/libjage_player.so", 8}, {"assets/packs/a.jagepack", 8}});
    a::PackageInputs prepared;
    prepared.entries = apk;
    std::string had_seed, had_options;
    const bool seeded = p::get_env("JAGE_BUILD_SIGNING_KEY", had_seed), optioned = p::get_env("JAVA_TOOL_OPTIONS", had_options);
    JAGE_CHECK(p::set_env("JAGE_BUILD_SIGNING_KEY", seed) && p::set_env("JAGE_TEST_UPLOAD_PASS", password) && p::set_env("JAVA_TOOL_OPTIONS", "-Djage.leak=1"));
    // the runs of the log, each with the variables it saw
    const auto runs = [&]() {
        std::string text;
        (void)p::read_text(log, text);
        std::vector<std::string> out;
        for (std::size_t at = 0; (at = text.find("run ", at)) != std::string::npos;) {
            const std::size_t next = text.find("\nrun ", at + 1);
            out.push_back(text.substr(at, next == std::string::npos ? std::string::npos : next + 1 - at));
            at = next == std::string::npos ? text.size() : next + 1;
        }
        (void)p::remove_file(log);
        return out;
    };
    a::BundleResult result;
    std::string error;
    const bool apksigned = a::package_bundle(job, prepared, result, error);
    jage::test::check(apksigned, error.c_str());
    JAGE_CHECK(result.signer == "apksigner" && result.key == "release" && p::exists(p::join(job.out, "Game.aab")));
    JAGE_CHECK(!p::exists(p::join(work, "bundle/base.zip")) && !p::exists(p::join(work, "bundle/unsigned.aab")) && !p::exists(p::join(work, "bundle/bundle.aab")));
    std::size_t signers = 0;
    for (const std::string& run : runs()) {
        JAGE_CHECK(!has(run, seed));
        const bool signer = has(run, t.apksigner_jar + " sign");
        signers += signer ? 1 : 0;
        JAGE_CHECK(has(run, password) == signer);
        if (signer || has(run, "build-bundle")) JAGE_CHECK(!has(run, "-Djage.leak"));
    }
    JAGE_CHECK(signers == 1);
    job.bundle.jarsigner = true;
    const bool jarsigned = a::package_bundle(job, prepared, result, error);
    jage::test::check(jarsigned, error.c_str());
    JAGE_CHECK(result.signer == "jarsigner" && result.key == "release");
    std::size_t jarsigners = 0;
    for (const std::string& run : runs()) {
        JAGE_CHECK(!has(run, seed) && !has(run, t.apksigner_jar + " sign"));
        if (!run.starts_with("run jarsigner ")) { JAGE_CHECK(!has(run, password)); continue; }
        ++jarsigners;
        JAGE_CHECK(has(run, "run jarsigner -J-Duser.language=en -J-Duser.region=US -keystore " + job.signing.keystore + " -storepass:env JAGE_TEST_UPLOAD_PASS -signedjar " +
                            p::join(job.out, "Game.aab") + " " + p::join(work, "bundle/unsigned.aab") + " upload\n") &&
                   has(run, password) && !has(run, "-Djage.leak"));
    }
    JAGE_CHECK(jarsigners == 1);
    // the jar changed between its check and its run: refused, bundletool never started
    JAGE_CHECK(p::write_text(bundletool, "another jar"));
    JAGE_CHECK(!a::package_bundle(job, prepared, result, error) && has(error, "changed after its check"));
    for (const std::string& run : runs()) JAGE_CHECK(!has(run, "build-bundle"));
    JAGE_CHECK(seeded ? p::set_env("JAGE_BUILD_SIGNING_KEY", had_seed) : p::unset_env("JAGE_BUILD_SIGNING_KEY"));
    JAGE_CHECK(optioned ? p::set_env("JAVA_TOOL_OPTIONS", had_options) : p::unset_env("JAVA_TOOL_OPTIONS"));
    JAGE_CHECK(p::unset_env("JAGE_TEST_UPLOAD_PASS"));
}
#endif

// Acceptance: paired astc and etc2 texture packs move into the targeted jage_textures asset pack and enable TEXTURE_COMPRESSION_FORMAT splits.
JAGE_TEST(android, paired_texture_packs_target_tcf_in_bundle_plan_and_config) {
    const std::vector<b::ZipEntry> both = bundle_assets({
        {"assets/manifest.json", 10},
        {"assets/packs/base.jagepack", 20},
        {"assets/packs/jage.textures-astc.jagepack", 35},
        {"assets/packs/jage.textures-etc2.jagepack", 40},
    });
    a::BundleLimits limits;
    limits.base = 500;
    limits.asset_pack = 100;
    std::vector<a::BundleModule> modules;
    std::string error;
    JAGE_CHECK(a::plan_bundle_modules(both, 10, false, limits, modules, error));
    JAGE_CHECK(modules.size() == 2 && modules[0].name == "base" && modules[1].name == a::kTextureAssetPack && modules[1].targeted_textures);
    JAGE_CHECK(modules[0].assets == std::vector<std::size_t>({0, 1}) && modules[1].assets == std::vector<std::size_t>({2, 3}));
    // With player.android_asset_packs, shared packs leave into jage_packs and paired texture packs stay in jage_textures.
    JAGE_CHECK(a::plan_bundle_modules(both, 10, true, limits, modules, error));
    JAGE_CHECK(modules.size() == 3 && modules[0].name == "base" && modules[1].name == a::kAssetPack && !modules[1].targeted_textures &&
               modules[2].name == a::kTextureAssetPack && modules[2].targeted_textures);
    // A single-format mobile build (astc alone) creates no TCF-targeted module.
    const std::vector<b::ZipEntry> single = bundle_assets({{"assets/manifest.json", 10}, {"assets/packs/jage.textures-astc.jagepack", 35}});
    JAGE_CHECK(a::plan_bundle_modules(single, 10, false, limits, modules, error) && modules.size() == 1 && modules[0].name == "base");
    // BundleConfig.json enables TEXTURE_COMPRESSION_FORMAT with suffixStripping when texture targeting is on.
    const j::Value cfg = parse(a::bundle_config_json(std::vector<std::string>{"assets/packs/jage.textures-astc.jagepack"}, true));
    const j::Value* dims = cfg.find("optimizations")->find("splitsConfig")->find("splitDimension");
    JAGE_CHECK(dims != nullptr && dims->as_array().size() == 2 &&
               dims->as_array()[0].find("value")->as_string() == "ABI" && dims->as_array()[0].find("negate")->as_bool() &&
               dims->as_array()[1].find("value")->as_string() == "TEXTURE_COMPRESSION_FORMAT" && !dims->as_array()[1].find("negate")->as_bool() &&
               dims->as_array()[1].find("suffixStripping") != nullptr &&
               dims->as_array()[1].find("suffixStripping")->find("enabled")->as_bool() &&
               dims->as_array()[1].find("suffixStripping")->find("defaultSuffix")->as_string().empty());
}

// The pinned bundletool splits the formats by device and keeps both in the universal APK.
JAGE_TEST(android, package_bundle_splits_astc_and_etc2_by_device_spec_and_keeps_both_in_universal) {
    std::string jar, missing;
    if (!a::find_bundletool("", "", jar, missing)) {
        std::printf("  skipped: %s\n", missing.c_str());
        return;
    }
    a::Tools tools;
    if (!a::find_tools({}, {}, {}, tools, missing)) {
        std::printf("  skipped: %s\n", missing.c_str());
        return;
    }
    const jage::test::TempDir dir_tmp("android-tcf-aab", false);
    const std::string& dir = dir_tmp.path();
    const std::string work = p::join(dir, std::string(a::kWorkFolder));
    JAGE_CHECK(p::create_directories(work));
    a::ApkJob job;
    job.tools = tools;
    job.out = dir;
    job.apk_name = "TcfProbe.apk";
    job.settings.package = "de.silentfuture.tcfprobe";
    job.settings.label = "TcfProbe";
    job.settings.version_name = "1.0.0";
    job.settings.version_code = 1;
    job.bundle.bundletool = jar;
    job.bundle.aab_name = "TcfProbe.aab";
    const std::string manifest =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\"\n"
        "          package=\"de.silentfuture.tcfprobe\" android:versionCode=\"1\" android:versionName=\"1.0.0\">\n"
        "    <uses-sdk android:minSdkVersion=\"25\" android:targetSdkVersion=\"35\"/>\n"
        "    <application android:label=\"TcfProbe\" android:hasCode=\"false\"/>\n"
        "</manifest>\n";
    JAGE_CHECK(p::write_text(p::join(work, "AndroidManifest.xml"), manifest));
    JAGE_CHECK(p::write_text(p::join(work, "ids.txt"), ""));

    a::PackageInputs prepared;
    prepared.entries.push_back(b::ZipEntry{"assets/manifest.json", std::vector<std::uint8_t>{'{', '}'}, false});
    prepared.entries.push_back(b::ZipEntry{"assets/packs/base.jagepack", std::vector<std::uint8_t>(16384, 0x11), false});
    prepared.entries.push_back(b::ZipEntry{"assets/packs/jage.textures-astc.jagepack", std::vector<std::uint8_t>(65536, 0xA5), false});
    prepared.entries.push_back(b::ZipEntry{"assets/packs/jage.textures-etc2.jagepack", std::vector<std::uint8_t>(81920, 0xE2), false});

    a::BundleResult res;
    std::string error;
    JAGE_CHECK(a::package_bundle(job, prepared, res, error));
    if (!error.empty()) std::printf("  package_bundle error: %s\n", error.c_str());
    JAGE_CHECK(p::exists(res.aab) && res.asset_packs.size() == 1 && res.asset_packs[0].name == a::kTextureAssetPack);

    std::vector<std::pair<std::string, std::string>> env = tools.environment;
    env.insert(env.end(), {{"JAVA_TOOL_OPTIONS", ""}, {"JDK_JAVA_OPTIONS", ""}, {"_JAVA_OPTIONS", ""}});
    const auto run_bt = [&](std::initializer_list<std::string> args) {
        std::vector<std::string> owned(args);
        std::vector<std::string_view> views(owned.begin(), owned.end());
        p::ProcessResult r;
        const bool ok = p::run_process(p::ProgramClass::Toolchain, tools.java, views, r, dir, env) && r.exit_code == 0;
        if (!ok) std::printf("  bundletool failed (rc=%d): %s\n", r.exit_code, r.stderr_text.c_str());
        return ok;
    };
    JAGE_CHECK(run_bt({"-jar", jar, "validate", "--bundle=" + res.aab}));

    const std::string astc_spec = p::join(dir, "spec-astc.json"), etc2_spec = p::join(dir, "spec-etc2.json");
    JAGE_CHECK(p::write_text(astc_spec, R"({"supportedAbis":["arm64-v8a"],"supportedLocales":["en"],"screenDensity":420,"sdkVersion":34,"deviceFeatures":["reqGlEsVersion=0x30002"],"glExtensions":["GL_KHR_texture_compression_astc_ldr"]})"));
    JAGE_CHECK(p::write_text(etc2_spec, R"({"supportedAbis":["arm64-v8a"],"supportedLocales":["en"],"screenDensity":420,"sdkVersion":29,"deviceFeatures":["reqGlEsVersion=0x30000"],"glExtensions":[]})"));

    const auto inspect_apks = [&](const std::string& apks_path, bool& has_astc, bool& has_etc2, bool& stored_ok, std::uint64_t& total_bytes) {
        has_astc = has_etc2 = false;
        stored_ok = true;
        total_bytes = 0;
        b::ZipTree outer;
        std::string err;
        if (!outer.open(apks_path, "", err)) return false;
        for (const std::string& member : outer.names()) {
            if (!member.ends_with(".apk")) continue;
            std::vector<std::uint8_t> apk_bytes;
            if (!outer.read(member, apk_bytes)) return false;
            total_bytes += apk_bytes.size();
            const std::string tmp_apk = p::join(dir, "inspect-" + std::to_string(total_bytes) + ".apk");
            if (!p::write_file(tmp_apk, apk_bytes)) return false;
            b::ZipTree inner;
            if (!inner.open(tmp_apk, "", err)) return false;
            for (const std::string& f : inner.names()) {
                if (f == "assets/packs/jage.textures-astc.jagepack") {
                    has_astc = true;
                    std::uint64_t off = 0;
                    if (!inner.offset_of(f, off)) stored_ok = false;
                }
                if (f == "assets/packs/jage.textures-etc2.jagepack") {
                    has_etc2 = true;
                    std::uint64_t off = 0;
                    if (!inner.offset_of(f, off)) stored_ok = false;
                }
            }
            (void)p::remove_file(tmp_apk);
        }
        return true;
    };

    const std::string astc_apks = p::join(dir, "astc.apks"), etc2_apks = p::join(dir, "etc2.apks"), uni_apks = p::join(dir, "universal.apks");
    JAGE_CHECK(run_bt({"-jar", jar, "build-apks", "--bundle=" + res.aab, "--output=" + astc_apks, "--overwrite", "--device-spec=" + astc_spec, "--aapt2=" + tools.aapt2}));
    JAGE_CHECK(run_bt({"-jar", jar, "build-apks", "--bundle=" + res.aab, "--output=" + etc2_apks, "--overwrite", "--device-spec=" + etc2_spec, "--aapt2=" + tools.aapt2}));
    JAGE_CHECK(run_bt({"-jar", jar, "build-apks", "--bundle=" + res.aab, "--output=" + uni_apks, "--overwrite", "--mode=universal", "--aapt2=" + tools.aapt2}));

    bool a_astc = false, a_etc2 = false, a_stored = false;
    bool e_astc = false, e_etc2 = false, e_stored = false;
    bool u_astc = false, u_etc2 = false, u_stored = false;
    std::uint64_t a_bytes = 0, e_bytes = 0, u_bytes = 0;
    JAGE_CHECK(inspect_apks(astc_apks, a_astc, a_etc2, a_stored, a_bytes) && a_astc && !a_etc2 && a_stored);
    JAGE_CHECK(inspect_apks(etc2_apks, e_astc, e_etc2, e_stored, e_bytes) && !e_astc && e_etc2 && e_stored);
    JAGE_CHECK(inspect_apks(uni_apks, u_astc, u_etc2, u_stored, u_bytes) && u_astc && u_etc2 && u_stored);
    std::printf("  TCF bundletool proof: aab=%llu B, astc_split=%llu B, etc2_split=%llu B, universal=%llu B\n",
                static_cast<unsigned long long>(res.size), static_cast<unsigned long long>(a_bytes),
                static_cast<unsigned long long>(e_bytes), static_cast<unsigned long long>(u_bytes));
}
