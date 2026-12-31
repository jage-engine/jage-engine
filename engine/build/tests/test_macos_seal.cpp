// The macOS bundle's seal (manual 28, "The macOS application"): nested code first, the manifest's marks, the computed entitlements, every refusal before a signature.
#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/macos_seal.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace c = jage::build::codesign;
namespace m = jage::build::macos;
namespace p = jage::platform;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }
bool on_mac() { return jage::build::host_platform() == "macos"; }

class Variable {
public:
    Variable(std::string name, const std::string& value) : name_(std::move(name)) {
        had_ = p::get_env(name_, before_);
        JAGE_CHECK(p::set_env(name_, value));
    }
    ~Variable() { (void)(had_ ? p::set_env(name_, before_) : p::unset_env(name_)); }
    Variable(const Variable&) = delete;
    Variable& operator=(const Variable&) = delete;
private:
    std::string name_, before_;
    bool had_ = false;
};

// A bundle as jage build lays it out: the executable, a library beside it, the game library in Resources, the manifest that lists them.
std::string make_bundle(const std::string& dir, bool marked) {
    const std::string app = p::join(dir, "Probe.app");
    JAGE_CHECK(p::create_directories(p::join(app, "Contents/MacOS")) && p::create_directories(p::join(app, "Contents/Resources/game")));
    std::vector<std::uint8_t> program;
    JAGE_CHECK(p::read_file("/usr/bin/true", program));
    for (const char* name : {"Contents/MacOS/Probe", "Contents/MacOS/libprobe.dylib", "Contents/Resources/game/JageGame.dylib"})
        JAGE_CHECK(p::write_file(p::join(app, name), program) && p::set_executable(p::join(app, name)));
    jage::build::AppSettings settings;
    settings.name = "Probe";
    settings.identifier = "de.silentfuture.jage-test.probe";
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), jage::build::info_plist(settings, "Probe", 1, std::string(64, '0'), "15.0")));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/data.txt"), "resource\n"));
    const std::string mark = marked ? ", \"signed\": true" : "";
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/manifest.json"),
                             "{\"files\": [{\"path\": \"../MacOS/Probe\", \"class\": \"runtime\", \"signed\": true}, {\"path\": \"../MacOS/libprobe.dylib\", \"class\": \"runtime\"" + mark +
                                 "}, {\"path\": \"data.txt\", \"class\": \"data\"}, {\"path\": \"game/JageGame.dylib\", \"class\": \"code\"" + mark + "}], \"player\": {\"game\": \"game/JageGame.dylib\"}}\n"));
    return app;
}

std::string write_entitlements(const std::string& dir, std::string_view key) {
    const std::string f = p::join(dir, "entitlements.plist");
    JAGE_CHECK(p::write_text(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>" + std::string(key) + "</key><true/></dict></plist>\n"));
    return f;
}

std::string codesign_display(const std::string& path, bool entitlements) {
    const std::vector<std::string_view> args = entitlements ? std::vector<std::string_view>{"--display", "--entitlements", "-", "--xml", path} : std::vector<std::string_view>{"--display", "--verbose=4", path};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/codesign", args, r) && r.exit_code == 0);
    return r.stdout_text + r.stderr_text;
}

std::vector<std::uint8_t> bytes_of(const std::string& path) {
    std::vector<std::uint8_t> b;
    JAGE_CHECK(p::read_file(path, b));
    return b;
}

bool keys_are(const std::vector<std::pair<std::string, bool>>& keys, std::vector<std::string> want) {
    std::vector<std::string> got;
    for (const auto& [k, on] : keys) if (on) got.push_back(k);
    return got == want;
}

}  // namespace

JAGE_TEST(macos_seal, a_finished_bundle_is_sealed_nested_first_hardened_with_the_entitlements_its_info_plist_names) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-finished");
    const std::string dir = tmp.path(), app = make_bundle(dir, true);
    // the build's Info.plist names the computed entitlements for the seal on another Mac
    const std::vector<std::pair<std::string, bool>> computed{{"com.apple.security.device.audio-input", true}};
    std::string plist;
    JAGE_CHECK(p::read_text(p::join(app, "Contents/Info.plist"), plist));
    plist.insert(plist.rfind("</dict>"), m::info_plist_entitlements(computed));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), plist));
    std::vector<std::pair<std::string, bool>> back;
    std::string error;
    JAGE_CHECK(m::bundle_entitlements(app, back, error) && back == computed);
    m::SealOptions dry;
    dry.identity = std::string(c::kDryRun);
    m::SealReport r;
    const bool sealed = m::seal_finished_bundle(dir, dry, r, error);
    if (!sealed) std::printf("    %s\n", error.c_str());
    const std::vector<std::string> nested{"Contents/Resources/game/JageGame.dylib", "Contents/MacOS/libprobe.dylib"};
    // the dry run has no team, so library validation, which compares teams, is off in it alone
    const std::vector<std::string> carried{"com.apple.security.cs.disable-library-validation", "com.apple.security.device.audio-input"};
    JAGE_CHECK(sealed && r.app_signing == "dry-run" && r.nested == nested && r.stages.size() == 1 && r.stages[0].name == "sign" && r.entitlements == carried);
    for (const std::string& n : nested) JAGE_CHECK(has(codesign_display(p::join(app, n), false), "flags=0x10002(adhoc,runtime)") && !has(codesign_display(p::join(app, n), true), "audio-input"));
    JAGE_CHECK(has(codesign_display(app, false), "flags=0x10002(adhoc,runtime)") && has(codesign_display(app, true), "com.apple.security.device.audio-input"));
    c::Report checked;
    JAGE_CHECK(c::verify(app, c::Kind::AppleBundle, checked, error) && checked.signer == "ad hoc" && !checked.notarized);
    const jage::core::json::Object json = m::seal_json(r);
    JAGE_CHECK(json.size() == 11 && json[0].first == "app_signing" && json[0].second.as_string() == "dry-run" && !r.quarantined && r.warnings.empty());
}

JAGE_TEST(macos_seal, a_bundle_whose_manifest_lacks_the_signed_marks_is_refused_with_the_build_that_makes_them) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-unmarked");
    const std::string dir = tmp.path(), app = make_bundle(dir, false);
    const std::vector<std::uint8_t> before = bytes_of(p::join(app, "Contents/MacOS/libprobe.dylib"));
    m::SealOptions dry;
    dry.identity = std::string(c::kDryRun);
    m::SealReport r;
    std::string error;
    JAGE_CHECK(!m::seal_finished_bundle(app, dry, r, error) && has(error, "lists ../MacOS/libprobe.dylib without the signed mark") && has(error, "jage build --platform macos --sign-identity dry-run"));
    JAGE_CHECK(bytes_of(p::join(app, "Contents/MacOS/libprobe.dylib")) == before && !p::exists(p::join(app, "Contents/_CodeSignature")));
}

JAGE_TEST(macos_seal, a_quarantined_bundle_sealed_without_notarisation_is_named_with_the_hang_it_meets) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-quarantined");
    const std::string dir = tmp.path(), app = make_bundle(dir, true);
    p::ProcessResult x;
    const std::vector<std::string_view> mark{"-w", "com.apple.quarantine", "0081;00000000;Safari;", app};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/xattr", mark, x) && x.exit_code == 0);
    JAGE_CHECK(m::quarantined(app) && !m::quarantined(dir));
    m::SealOptions dry;
    dry.identity = std::string(c::kDryRun);
    m::SealReport r;
    std::string error;
    JAGE_CHECK(m::seal_finished_bundle(app, dry, r, error) && r.quarantined && r.warnings.size() == 1);
    JAGE_CHECK(!r.warnings.empty() && has(r.warnings[0], "quarantine attribute and no notarisation") && has(r.warnings[0], "_dyld_start") && has(r.warnings[0], "--notarize"));
}

JAGE_TEST(macos_seal, notarize_without_an_identity_is_a_usage_error) {
    const Variable identity("JAGE_APPLE_SIGN_IDENTITY", "");
    m::SealOptions o;
    std::string error;
    JAGE_CHECK(!m::read_seal_options("", true, "jage-notary", "", o, error) && has(error, "--notarize needs --sign-identity") && has(error, "never an ad hoc one"));
    JAGE_CHECK(m::read_seal_options("", false, "", "", o, error) && o.identity == "-" && !o.notarize);
    if (!on_mac()) JAGE_CHECK(!m::read_seal_options("dry-run", false, "", "", o, error) && has(error, "run on macOS only"));
}

JAGE_TEST(macos_seal, an_identity_this_keychain_does_not_hold_is_refused_before_anything_is_signed) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-missing");
    const std::string dir = tmp.path(), app = make_bundle(dir, true);
    const std::vector<std::uint8_t> before = bytes_of(p::join(app, "Contents/MacOS/libprobe.dylib"));
    m::SealOptions o;
    o.identity = "Developer ID Application: Nobody Of This Keychain (ZZZZZZZZZZ)";
    m::SealReport r;
    std::string error;
    JAGE_CHECK(!m::seal_finished_bundle(app, o, r, error) && has(error, "is no signing identity of this Mac") && has(error, "security find-identity -v -p codesigning"));
    JAGE_CHECK(bytes_of(p::join(app, "Contents/MacOS/libprobe.dylib")) == before && !p::exists(p::join(app, "Contents/_CodeSignature")));
}

JAGE_TEST(macos_seal, a_name_two_identities_share_is_refused_and_the_sha1_chooses) {
    const std::string listing = "  1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Developer ID Application: Example Studio (ABCDE12345)\"\n"
                                "  2) 89ABCDEF0123456789ABCDEF0123456789ABCDEF \"Developer ID Application: Example Studio (ABCDE12345)\"\n"
                                "     2 valid identities found\n";
    const std::vector<c::Report> all = c::parse_identities(c::Kind::AppleBundle, listing);
    c::Report found;
    std::string error;
    JAGE_CHECK(all.size() == 2 && !c::choose_identity(c::Kind::AppleBundle, all, "Developer ID Application: Example Studio", found, error) && has(error, "names 2 identities: give the SHA-1 of one"));
    JAGE_CHECK(c::choose_identity(c::Kind::AppleBundle, all, "89abcdef0123456789abcdef0123456789abcdef", found, error) && found.digest == "89ABCDEF0123456789ABCDEF0123456789ABCDEF" && found.team == "ABCDE12345");
}

JAGE_TEST(macos_seal, get_task_allow_is_refused_before_anything_is_signed) {
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    jage::core::json::Value settings;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"player": {"macos": {"entitlements": {"com.apple.security.get-task-allow": true}}}})", settings, perr));
    JAGE_CHECK(!m::read_project_entitlements(settings, keys, error) && has(error, "lets any debugger attach"));
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-task-allow");
    const std::string dir = tmp.path(), app = make_bundle(dir, true);
    const std::vector<std::uint8_t> before = bytes_of(p::join(app, "Contents/MacOS/Probe"));
    m::SealOptions dry;
    dry.identity = std::string(c::kDryRun);
    dry.entitlements = write_entitlements(dir, "com.apple.security.get-task-allow");
    m::SealReport r;
    JAGE_CHECK(!m::seal_finished_bundle(app, dry, r, error) && has(error, "grants get-task-allow"));
    JAGE_CHECK(bytes_of(p::join(app, "Contents/MacOS/Probe")) == before && !p::exists(p::join(app, "Contents/_CodeSignature")));
}

namespace {

// A project.json's keys as computed, then sealed as a dry run: the entitlements the executable and each nested file carry.
struct Sealed {
    std::vector<std::pair<std::string, bool>> computed;
    std::string executable;
    std::vector<std::string> nested;
};

Sealed seal_project(const std::string& name, std::string_view project_json) {
    Sealed s;
    jage::core::json::Value settings;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(project_json, settings, perr));
    m::EntitlementInputs in;
    std::string error;
    JAGE_CHECK(m::read_entitlement_inputs(settings, in, error));
    s.computed = m::computed_entitlements(in);
    if (!on_mac()) return s;
    const jage::test::TempDir tmp(name);
    const std::string app = make_bundle(tmp.path(), true);
    const std::vector<std::string> nested{"Contents/MacOS/libprobe.dylib", "Contents/Resources/game/JageGame.dylib"};
    m::SealOptions dry;
    dry.identity = std::string(c::kDryRun);
    m::SealReport r;
    const bool sealed = m::seal_bundle(app, nested, s.computed, dry, r, error);
    if (!sealed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(sealed);
    s.executable = codesign_display(p::join(app, "Contents/MacOS/Probe"), true);
    for (const std::string& n : nested) s.nested.push_back(codesign_display(p::join(app, n), true));
    return s;
}

}  // namespace

JAGE_TEST(macos_seal, a_project_with_steamworks_gets_library_validation_off_and_dyld_variables_on_the_executable) {
    const Sealed s = seal_project("macos-seal-steam", R"({"player": {"native_libraries": {"osx-arm64": ["native/osx-arm64/libsteam_api.dylib"], "win-x64": ["native/win-x64/steam_api64.dll"]}}})");
    JAGE_CHECK(keys_are(s.computed, {"com.apple.security.cs.allow-dyld-environment-variables", "com.apple.security.cs.disable-library-validation"}));
    if (!on_mac()) return;
    JAGE_CHECK(has(s.executable, "com.apple.security.cs.allow-dyld-environment-variables") && has(s.executable, "com.apple.security.cs.disable-library-validation"));
    for (const std::string& n : s.nested) JAGE_CHECK(!has(n, "com.apple.security"));
}

JAGE_TEST(macos_seal, a_project_without_steamworks_gets_neither_and_a_native_client_none) {
    const Sealed s = seal_project("macos-seal-no-steam", R"({"player": {"native_libraries": {"osx-arm64": ["native/osx-arm64/libjage_testplugin.dylib"]}}})");
    JAGE_CHECK(s.computed.empty());
    if (!on_mac()) return;
    // the dry run's own library validation key is the one key it carries; a Developer ID seal carries the computed keys alone
    JAGE_CHECK(!has(s.executable, "com.apple.security.cs.allow-dyld-environment-variables") && has(s.executable, "com.apple.security.cs.disable-library-validation"));
    for (const std::string& n : s.nested) JAGE_CHECK(!has(n, "com.apple.security"));
}

JAGE_TEST(macos_seal, the_build_kind_and_usage_compute_their_keys_and_the_sandbox_is_refused) {
    m::EntitlementInputs in;
    in.usage = {"microphone"};
    JAGE_CHECK(keys_are(m::computed_entitlements(in), {"com.apple.security.device.audio-input"}));
    in.usage.clear();
    in.coreclr = true;
    JAGE_CHECK(keys_are(m::computed_entitlements(in), {"com.apple.security.cs.allow-dyld-environment-variables", "com.apple.security.cs.allow-jit", "com.apple.security.cs.allow-unsigned-executable-memory",
                                                       "com.apple.security.cs.disable-library-validation"}));
    jage::core::json::Value settings;
    jage::core::json::ParseError perr;
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    JAGE_CHECK(jage::core::json::parse(R"({"player": {"macos": {"entitlements": {"com.apple.security.app-sandbox": true}}}})", settings, perr) && !m::read_project_entitlements(settings, keys, error) &&
               has(error, "no Hardened Runtime or resource entitlement"));
    JAGE_CHECK(m::entitlements_plist(m::computed_entitlements(in)) == m::entitlements_plist(m::computed_entitlements(in)));
}

namespace {

// A signed manifest in `layout` of these files, each {path, bytes, marked signed}, with `game` as the game library.
void write_manifest(const std::string& layout, const std::vector<std::tuple<std::string, std::vector<std::uint8_t>, bool>>& files, const std::string& game, const std::string& tag) {
    namespace j = jage::core::json;
    j::Array list;
    for (const auto& [path, bytes, marked] : files) {
        j::Object f{{"path", j::Value(path)}, {"class", j::Value("code")}, {"size", j::Value(static_cast<std::uint64_t>(bytes.size()))}, {"hash", j::Value(jage::core::sha256(bytes).hex())}};
        if (marked) f.emplace_back("signed", j::Value(true));
        list.emplace_back(std::move(f));
    }
    const j::Value m(j::Object{{"format", j::Value("jage-build")}, {"version", j::Value(jage::build::kManifestVersion)}, {"identity", j::Value(j::Object{{"build", j::Value(tag)}, {"code", j::Value("")}})},
                               {"player", j::Value(j::Object{{"game", j::Value(game)}, {"game_patch", j::Value("")}, {"game_hash", j::Value("")}})}, {"files", j::Value(std::move(list))}});
    const std::string text = j::write(m) + "\n";
    const jage::build::SigningKey key = jage::build::SigningKey::development();
    JAGE_CHECK(p::write_text(p::join(layout, "manifest.json"), text) && p::write_text(p::join(layout, "manifest.sig"), key.sign_hex(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
}

// A bundle sealed with an identity whose game library differs from a code base's by one byte: the bundle and the base's layout.
std::pair<std::string, std::string> rebase_pair(const std::string& dir) {
    const std::string app = make_bundle(dir, true), base = p::join(dir, "base");
    std::vector<std::uint8_t> old_library = bytes_of(p::join(app, "Contents/Resources/game/JageGame.dylib")), next = old_library;
    next[next.size() / 2] ^= 0x5a;
    JAGE_CHECK(p::write_file(p::join(app, "Contents/Resources/game/JageGame.dylib"), next));
    const std::vector<std::uint8_t> program = bytes_of(p::join(app, "Contents/MacOS/Probe"));
    write_manifest(p::join(app, "Contents/Resources"), {{"../MacOS/Probe", program, true}, {"../MacOS/libprobe.dylib", program, true}, {"game/JageGame.dylib", next, true}}, "game/JageGame.dylib", "next");
    JAGE_CHECK(p::create_directories(p::join(base, "game")) && p::write_file(p::join(base, "game/JageGame.dylib"), old_library));
    write_manifest(base, {{"game/JageGame.dylib", old_library, true}}, "game/JageGame.dylib", "base");
    return {app, base};
}

std::string info_plist_text(const std::string& app) {
    std::string text;
    JAGE_CHECK(p::read_text(p::join(app, "Contents/Info.plist"), text));
    return text;
}

std::string entitlements_file(const std::string& dir, const std::string& name, std::string_view text) {
    const std::string f = p::join(dir, name);
    JAGE_CHECK(p::write_text(f, text));
    return f;
}

}  // namespace

JAGE_TEST(macos_seal, jage_build_leaves_a_rebased_bundle_to_its_own_seal_and_jage_patch_seals_it_again) {
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-rebase");
    const auto [app, base] = rebase_pair(tmp.path());
    // the environment names an identity this Mac lacks: a seal from it fails, and jage build gave its own options
    const Variable identity("JAGE_APPLE_SIGN_IDENTITY", "Developer ID Application: Nobody Of This Keychain (ZZZZZZZZZZ)");
    std::string id, error;
    const bool rebased = jage::build::rebase_game_code(p::join(app, "Contents/Resources"), base, jage::build::SigningKey::development(), id, error, true);
    if (!rebased) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(rebased && has(info_plist_text(app), "<string>" + id.substr(0, 12) + "</string>") && !p::exists(p::join(app, "Contents/_CodeSignature")));
    // jage patch code-base has no seal after it: the rebase seals the bundle with the environment's identity
    const jage::test::TempDir again("macos-seal-rebase-patch");
    const auto [patched, patched_base] = rebase_pair(again.path());
    const Variable dry("JAGE_APPLE_SIGN_IDENTITY", "dry-run");
    JAGE_CHECK(jage::build::rebase_game_code(p::join(patched, "Contents/Resources"), patched_base, jage::build::SigningKey::development(), id, error) && has(codesign_display(patched, false), "flags=0x10002(adhoc,runtime)"));
}

JAGE_TEST(macos_seal, an_entitlements_file_that_is_no_property_list_is_refused_not_read_as_no_keys) {
    const jage::test::TempDir tmp("macos-seal-no-plist");
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    for (const char* text : {"com.apple.security.cs.allow-jit = true\n", "<?xml version=\"1.0\"?>\n<array><string>x</string></array>\n", ""}) {
        error.clear();
        JAGE_CHECK(!m::read_entitlements_file(entitlements_file(tmp.path(), "bad.plist", text), keys, error) && has(error, "is no property list"));
    }
    JAGE_CHECK(m::read_entitlements_file(entitlements_file(tmp.path(), "empty.plist", "<?xml version=\"1.0\"?>\n<plist version=\"1.0\">\n<dict/>\n</plist>\n"), keys, error) && keys.empty());
}

JAGE_TEST(macos_seal, an_entitlements_file_that_grants_get_task_allow_or_names_a_key_twice_is_refused_when_it_is_read) {
    const jage::test::TempDir tmp("macos-seal-file-keys");
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    JAGE_CHECK(!m::read_entitlements_file(write_entitlements(tmp.path(), "com.apple.security.get-task-allow"), keys, error) && has(error, "grants get-task-allow"));
    const std::string twice = entitlements_file(tmp.path(), "twice.plist",
                                                "<plist version=\"1.0\"><dict><key>com.apple.security.cs.allow-jit</key><true/><key>com.apple.security.cs.allow-jit</key><false/></dict></plist>\n");
    JAGE_CHECK(!m::read_entitlements_file(twice, keys, error) && has(error, "names com.apple.security.cs.allow-jit twice"));
}

JAGE_TEST(macos_seal, spaced_empty_elements_read_as_booleans) {
    const jage::test::TempDir tmp("macos-seal-spaced");
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    const std::string f = entitlements_file(tmp.path(), "spaced.plist",
                                            "<plist version=\"1.0\"><dict>\n  <key>com.apple.security.cs.allow-jit</key>\n  <true />\n  <key>com.apple.security.device.camera</key>\n  <false\t/>\n</dict></plist>\n");
    const bool read = m::read_entitlements_file(f, keys, error);
    if (!read) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(read && keys == (std::vector<std::pair<std::string, bool>>{{"com.apple.security.cs.allow-jit", true}, {"com.apple.security.device.camera", false}}));
}

JAGE_TEST(macos_seal, a_projects_library_validation_setting_holds_on_a_rebuilt_game_library) {
    const jage::test::TempDir tmp("macos-seal-rebuilt-keys");
    const std::string app = p::join(tmp.path(), "Probe.app");
    JAGE_CHECK(p::create_directories(p::join(app, "Contents/Resources")));
    JAGE_CHECK(p::write_text(p::join(app, "Contents/Resources/manifest.json"), R"({"files": [], "player": {"game": "game/JageGame.dylib", "game_patch": "game/JageGame.dylib.patch"}})"));
    const auto plist_with = [&](const std::vector<std::pair<std::string, bool>>& keys) {
        JAGE_CHECK(p::write_text(p::join(app, "Contents/Info.plist"), "<plist version=\"1.0\">\n<dict>\n" + m::info_plist_entitlements(keys) + "</dict>\n</plist>\n"));
    };
    const std::string validation = "com.apple.security.cs.disable-library-validation";
    std::vector<std::pair<std::string, bool>> keys;
    std::string error;
    plist_with({{validation, false}});
    JAGE_CHECK(m::finished_entitlements(app, keys, error) && keys == (std::vector<std::pair<std::string, bool>>{{validation, false}}));
    plist_with({{"com.apple.security.device.camera", true}});
    JAGE_CHECK(m::finished_entitlements(app, keys, error) && keys == (std::vector<std::pair<std::string, bool>>{{validation, true}, {"com.apple.security.device.camera", true}}));
}

JAGE_TEST(macos_seal, nested_code_is_signed_deepest_first) {
    std::vector<std::string> paths{"Contents/MacOS/libz.dylib", "Contents/Frameworks/Steam.framework/Versions/A/Steam", "Contents/Frameworks/Steam.framework", "Contents/MacOS/liba.dylib",
                                   "Contents/Resources/game/JageGame.dylib"};
    m::inside_out(paths);
    JAGE_CHECK(paths == (std::vector<std::string>{"Contents/Frameworks/Steam.framework/Versions/A/Steam", "Contents/Resources/game/JageGame.dylib", "Contents/Frameworks/Steam.framework",
                                                  "Contents/MacOS/liba.dylib", "Contents/MacOS/libz.dylib"}));
}

JAGE_TEST(macos_seal, a_framework_build_takes_the_framework_variant_of_a_runtime_file) {
    namespace p = jage::platform;
    const jage::test::TempDir folder("runtime-variants", false);
    const std::string dir = folder.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "framework")));
    for (const char* f : {"jage-player", "jage-player-saver", "framework/jage-player-saver"}) JAGE_CHECK(p::write_text(p::join(dir, f), f));
    JAGE_CHECK(jage::build::runtime_source(dir, "jage-player-saver", true) == p::join(dir, "framework/jage-player-saver"));
    JAGE_CHECK(jage::build::runtime_source(dir, "jage-player-saver", false) == p::join(dir, "jage-player-saver"));
    JAGE_CHECK(jage::build::runtime_source(dir, "jage-player", true) == p::join(dir, "jage-player"));
    JAGE_CHECK(p::remove_directory(dir));
}

JAGE_TEST(macos_seal, a_screensaver_bundle_is_a_plug_in_whose_layout_and_seal_are_found_as_an_applications) {
    jage::build::AppSettings app;
    app.name = "Sea Game";
    app.identifier = "io.jage.seagame";
    app.version = "1.0";
    app.category = "public.app-category.games";
    const std::string plist = jage::build::info_plist(app, "Sea Game", 1, "abc", "14.0", true);
    JAGE_CHECK(has(plist, "<key>CFBundlePackageType</key>\n\t<string>BNDL</string>"));
    JAGE_CHECK(has(plist, "<string>" + std::string(jage::build::kSaverClass) + "</string>") && has(plist, "<string>io.jage.seagame.saver</string>"));
    JAGE_CHECK(!has(plist, "NSApplication") && !has(plist, "LSApplicationCategoryType") && !has(plist, "<string>APPL</string>"));
    const std::string app_plist = jage::build::info_plist(app, "Sea Game", 1, "abc", "14.0");
    JAGE_CHECK(has(app_plist, "<string>APPL</string>") && has(app_plist, "NSApplication") && has(app_plist, "<string>io.jage.seagame</string>"));
    JAGE_CHECK(jage::build::bundle_of_layout("/out/Sea Game.saver/Contents/Resources") == "/out/Sea Game.saver");
    JAGE_CHECK(jage::build::bundle_of_layout("/out/Sea Game.app/Contents/Resources") == "/out/Sea Game.app");
    JAGE_CHECK(jage::build::bundle_of_layout("/out/Sea Game/Contents/Resources").empty());
}

JAGE_TEST(macos_seal, notary_keychain_option_variable_and_cli) {
    const jage::build::Exporter* mac = jage::build::find_exporter("macos");
    JAGE_CHECK(mac != nullptr);
    if (mac != nullptr) {
        const std::span<const jage::build::ExporterOption> opts = mac->options();
        const bool listed = std::any_of(opts.begin(), opts.end(), [](const jage::build::ExporterOption& o) { return o.name == "notary-keychain"; });
        JAGE_CHECK(listed);
    }
    const jage::core::Command* seal_cmd = jage::core::find_command("seal");
    JAGE_CHECK(seal_cmd != nullptr && seal_cmd->usage.find("--notary-keychain") != std::string_view::npos);
    if (!on_mac()) return;
    const jage::test::TempDir tmp("macos-seal-notary-kc");
    const std::string dir = tmp.path(), app = make_bundle(dir, true);
    const std::string kc = p::join(dir, "custom.keychain-db");
    const std::string absent = p::join(dir, "absent.keychain-db");
    JAGE_CHECK(p::write_text(kc, "placeholder\n"));
    p::ProcessResult r;
    {
        const Variable env_kc("JAGE_NOTARY_KEYCHAIN", "");
        const std::string_view args[] = {"seal", app, "--sign-identity", "dry-run", "--notarize", "--notary-keychain", kc, "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 0);
        if (r.exit_code != 0) std::printf("    cli dry-run with --notary-keychain exit=%d out=%s\n", r.exit_code, r.stdout_text.c_str());
    }
    {
        const Variable env_kc("JAGE_NOTARY_KEYCHAIN", "");
        const std::string_view without_notarize[] = {"seal", app, "--sign-identity", "dry-run", "--notary-keychain", kc, "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, without_notarize, r) && r.exit_code == 2 && has(r.stdout_text, "--notary-keychain goes with --notarize"));
        const std::string_view args[] = {"seal", app, "--sign-identity", "dry-run", "--notarize", "--notary-keychain", absent, "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, r) && r.exit_code == 2 && has(r.stdout_text, "no notary keychain file at"));
        if (r.exit_code != 2 || !has(r.stdout_text, "no notary keychain file at"))
            std::printf("    cli absent --notary-keychain exit=%d out=%s\n", r.exit_code, r.stdout_text.c_str());
    }
    {
        const Variable env_kc("JAGE_NOTARY_KEYCHAIN", absent);
        const std::string_view with_notarize[] = {"seal", app, "--sign-identity", "dry-run", "--notarize", "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, with_notarize, r) && r.exit_code == 2 && has(r.stdout_text, "no notary keychain file at"));
        if (r.exit_code != 2 || !has(r.stdout_text, "no notary keychain file at"))
            std::printf("    env absent JAGE_NOTARY_KEYCHAIN --notarize exit=%d out=%s\n", r.exit_code, r.stdout_text.c_str());
        const std::string_view without_notarize[] = {"seal", app, "--sign-identity", "dry-run", "--json"};
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, without_notarize, r) && r.exit_code == 0);
    }
}
