#pragma once
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The seal of a macOS application bundle: its code signed nested first, notarised and stapled (manual 28, "The macOS application").
namespace jage::build::macos {

struct SealOptions {
    std::string identity = "-";  // "-": ad hoc; "dry-run": the hardened path ad hoc; a Developer ID Application name or SHA-1
    bool notarize = false;
    std::string notary_profile;   // the keychain item notarytool store-credentials made, never the credential
    std::string notary_keychain;  // optional keychain file holding the notary profile (notarytool --keychain)
    std::string entitlements;     // a property list that replaces the computed keys; empty: computed, or on a finished bundle its Info.plist's
};

struct SealStage {
    std::string name;  // sign, notarize, staple
    double seconds = 0;
};

struct SealReport {
    std::string app_signing;  // adhoc, dry-run, developer-id
    std::string signer, team;
    bool notarized = false, stapled = false, gatekeeper = false;
    std::vector<std::string> nested;        // bundle-relative, signed in this order before the bundle
    std::vector<std::string> entitlements;  // the keys set true on the main executable
    std::vector<SealStage> stages;
    bool quarantined = false;               // the bundle carries com.apple.quarantine, as a download does
    std::vector<std::string> warnings;
};

// What the computed entitlements follow: the build kind, the project's uses and libraries, its own map.
struct EntitlementInputs {
    bool coreclr = false;          // a --development --coreclr build: the .NET host's four keys
    bool rebuilt_game = false;     // the game library is rebuilt from a code base's diff at the start: no identity signed it
    std::vector<std::string> usage;              // player.usage names
    std::vector<std::string> native_libraries;   // player.native_libraries file names for osx-arm64
    std::vector<std::pair<std::string, bool>> project;  // player.macos.entitlements
};

// Whether the bundle folder or its executable carries com.apple.quarantine (macOS only, false elsewhere).
bool quarantined(std::string_view app);

// JAGE_APPLE_SIGN_IDENTITY, JAGE_NOTARY_KEYCHAIN_PROFILE and JAGE_NOTARY_KEYCHAIN under the command line's values; usage errors before anything is read.
[[nodiscard]] bool read_seal_options(std::string_view identity, bool notarize, std::string_view profile, std::string_view entitlements, SealOptions& out, std::string& error, std::string_view notary_keychain = {});
// player.macos.entitlements: a map of known keys to booleans; get-task-allow and the app sandbox are refused.
[[nodiscard]] bool read_project_entitlements(const core::json::Value& settings, std::vector<std::pair<std::string, bool>>& out, std::string& error);
// player.native_libraries osx-arm64 and player.macos.entitlements of a project into `out`; the build kind and usage stay the caller's.
[[nodiscard]] bool read_entitlement_inputs(const core::json::Value& settings, EntitlementInputs& out, std::string& error);
// The Steamworks library among a project's native libraries: its bundle loads Steam's libraries and overlay.
[[nodiscard]] bool uses_steam(std::span<const std::string> native_libraries);
// The keys the main executable carries, sorted; get-task-allow never.
[[nodiscard]] std::vector<std::pair<std::string, bool>> computed_entitlements(const EntitlementInputs& in);
// A property list of those keys, the same bytes for the same keys.
[[nodiscard]] std::string entitlements_plist(std::span<const std::pair<std::string, bool>> keys);
// The bundle-relative code its manifest marks signed, the main executable excepted; refused when a listed Mach-O lacks the mark.
[[nodiscard]] bool marked_code(std::string_view app, std::vector<std::string>& nested, std::string& error);
// Code paths in the order codesign signs them: the deepest first, then by name, so a bundle's inner code is signed before what holds it.
void inside_out(std::vector<std::string>& paths);
// Whether the manifest marks code beside the executable as signed: the bundle was sealed with an identity, not ad hoc.
[[nodiscard]] bool sealed_with_identity(std::string_view app);
// The entitlements as the Info.plist key JageEntitlements, which carries them from the build to a seal on another Mac.
[[nodiscard]] std::string info_plist_entitlements(std::span<const std::pair<std::string, bool>> keys);
// JageEntitlements of a bundle's Info.plist; none when it has no such key.
[[nodiscard]] bool bundle_entitlements(std::string_view app, std::vector<std::pair<std::string, bool>>& keys, std::string& error);
// The keys jage seal gives a finished bundle's executable: JageEntitlements, and library validation off for a rebuilt game library unless they name it.
[[nodiscard]] bool finished_entitlements(std::string_view app, std::vector<std::pair<std::string, bool>>& keys, std::string& error);
// The keys of an entitlements property list whose values are all true or false; get-task-allow and a key named twice are refused.
[[nodiscard]] bool read_entitlements_file(std::string_view file, std::vector<std::pair<std::string, bool>>& keys, std::string& error);
// Signs `nested` and then the bundle with `keys` (SealOptions::entitlements replaces them), notarises and staples when asked, and checks the result.
[[nodiscard]] bool seal_bundle(std::string_view app, std::span<const std::string> nested, std::span<const std::pair<std::string, bool>> keys, const SealOptions& options, SealReport& report, std::string& error);
// `jage seal`: a finished bundle sealed again with its manifest's marks and its Info.plist's entitlements, no build tree read.
[[nodiscard]] bool seal_finished_bundle(std::string_view app, const SealOptions& options, SealReport& report, std::string& error);
// The members of `--json`: app_signing, signer, team, notarized, stapled, nested, entitlements, stages.
[[nodiscard]] core::json::Object seal_json(const SealReport& report);

}  // namespace jage::build::macos

JAGE_FP_STRICT_END
