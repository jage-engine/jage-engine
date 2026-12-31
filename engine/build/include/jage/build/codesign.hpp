#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The operating systems' code signatures through the vendors' own tools, with a dry run that needs no certificate (manual 28, "Platform signatures").
namespace jage::build::codesign {

// What is signed: a Mach-O file, an application bundle, an installer package, a disk image, a Windows PE file, an APK, an Android App Bundle.
enum class Kind : std::uint8_t { AppleCode, AppleBundle, AppleInstaller, AppleDiskImage, WindowsImage, AndroidPackage, AndroidBundle };
// Release: a vendor's or the owner's key. Local: Apple's ad hoc or Android's debug key. DryRun: every step but the vendor's signature.
enum class Mode : std::uint8_t { Release, Local, DryRun };
// A signer certificate's revocation at the present time: Windows verify asks the CA's lists; NotChecked everywhere else.
enum class Revocation : std::uint8_t { NotChecked, Good, Revoked, Unknown };

inline constexpr std::string_view kDryRun = "dry-run";
inline constexpr std::string_view kAdHoc = "-";
inline constexpr std::string_view kDebugKey = "debug";
inline constexpr std::string_view kAndroidDebugKeystore = "debug.keystore";  // below <home>/.android, else JAGE_ANDROID_DEBUG_KEYSTORE

// Where a secret lies: the name of an environment variable or a file's path. The component passes it on and never holds the value.
struct SecretSource {
    std::string env, file;
    bool operator==(const SecretSource&) const = default;
};

struct AppleOptions {
    bool hardened = true, timestamp = true;
    bool development = false;         // an iOS development signature: an Apple Development identity and a development profile; may carry get-task-allow
    std::string entitlements;         // a property list file for the outermost code; empty: none
    std::string identifier;           // empty: the tool's own (the bundle identifier, the file name)
    std::vector<std::string> nested;  // code inside the bundle, relative to it, signed before it in this order
    bool operator==(const AppleOptions&) const = default;
};
struct WindowsOptions {
    bool timestamp = true;
    std::string timestamp_url;               // the RFC 3161 server of the certificate's vendor, http or https; the caller names it
    std::vector<std::uint8_t> trust_anchor;  // dry-run only: DER certificate trusted in memory as the exclusive root, never written to any store
    bool operator==(const WindowsOptions&) const = default;
};
struct AndroidOptions {
    std::string key_alias;
    SecretSource store_password, key_password;  // the key's: empty when the store's password opens it
    int min_sdk = 0;
    std::string java, apksigner_jar, keytool;   // the exporter's tools: the component looks up nothing of the Android SDK
    std::string jarsigner;                      // AndroidBundle: this JDK jarsigner signs in place of apksigner; empty: apksigner
    bool operator==(const AndroidOptions&) const = default;
};

struct Request {
    std::string path;  // signed in place; Android: the unsigned input
    std::string out;   // Android only: the signed file, another path than `path`
    Kind kind = Kind::AppleCode;
    // Apple: "-", "dry-run", a certificate's name or SHA-1. Windows: thumbprint:<sha1>, "dry-run". Android: "debug", keystore:<file>
    std::string identity;
    AppleOptions apple;
    WindowsOptions windows;
    AndroidOptions android;
};

struct Report {
    Mode mode = Mode::Release;
    std::string signer;  // the leaf certificate's common name (Windows: its simple display name), "ad hoc", "debug key", "keystore <file>"
    std::string issuer;  // the common name of the certificate that issued the leaf; empty for ad hoc and Android
    std::string key;     // SHA-256 of the leaf's DER SubjectPublicKeyInfo, lower-case hex; empty where the tool hands out no certificate
    std::string team;    // Apple's team identifier
    std::string digest;  // the code directory hash, a PE's Authenticode hash (SHA-256 or stronger), or a listed identity's SHA-1
    std::uint8_t schemes = 0;  // Android: bit n-1 set for APK signature scheme vn
    bool timestamped = false, notarized = false, stapled = false;  // Windows: timestamped by an RFC 3161 countersignature WinVerifyTrust verified
    Revocation revocation = Revocation::NotChecked;  // Revoked is also set beside a refusal
    std::string revocation_reason;                   // Unknown: why no answer counted, for example the CA's server not reached
    std::string skipped;             // true returned and nothing signed: why (an Apple ad hoc request off a Mac, no Mach-O to sign)
    std::vector<std::string> steps;  // "<step> <file>": structure, sign, verify, notarize, staple, debug-key; never a command line
    double notarize_seconds = 0, staple_seconds = 0;  // notarize: the submission with its wait, and the staple with its validation
};

// The identity's form alone, the first part of check_identity: no host, no tool, no file read.
[[nodiscard]] bool check_identity_form(const Request& request, std::string& error);
// The identity's form and its secret sources alone: what an exporter checks when it reads its options, before the input exists.
[[nodiscard]] bool check_identity(const Request& request, std::string& error);
// Every refusal that needs no tool, check_identity's included: nothing started, nothing written. sign() calls it first.
[[nodiscard]] bool check(const Request& request, std::string& error);
// Signs nested code first, then the container; ends with the vendor's own check where the kind has one.
[[nodiscard]] bool sign(const Request& request, Report& report, std::string& error);
// Who signed, timestamped, notarised and stapled; a changed file is named in `error`. The Android kinds are refused.
// `trust_anchor`: Windows dry-run or test use only, a DER certificate trusted in memory as the exclusive root; empty uses the system's roots.
[[nodiscard]] bool verify(std::string_view path, Kind kind, Report& report, std::string& error, std::span<const std::uint8_t> trust_anchor = {});
// A verdict read from a tool's exit code alone: Refused is the code's, ToolFailed a tool that is missing, does not start or stalls.
enum class Verdict : std::uint8_t { Pass, Refused, ToolFailed };
// codesign --verify --strict (--deep for a bundle) -R <requirement>, the requirement language's text: exit 0 passes, any other refuses; `why`
// names the changed files or the unmet requirement. macOS only; a path with a line break is refused, as by every call here.
[[nodiscard]] Verdict verify_requirement(std::string_view path, Kind kind, std::string_view requirement, std::string& why);
// Gatekeeper's verdict on running a bundle (spctl --assess --type execute), its exit code alone: a notarised Developer ID bundle passes.
[[nodiscard]] Verdict gatekeeper_accepts(std::string_view path, std::string& why);
// The requirement of a Developer ID Application signature of `team`: Apple's anchor, the Developer ID intermediate, the leaf's OU.
[[nodiscard]] std::string developer_id_requirement(std::string_view team);

// Submits to Apple's notary service and waits, staples the ticket where one staples and validates it; the profile "dry-run" submits nothing.
[[nodiscard]] bool notarize(std::string_view container, std::string_view keychain_profile, Report& report, std::string& error, std::string_view keychain = {});
// This machine's identities for `kind`: name in `signer`, team, SHA-1 in `digest`; Android: the debug keystore alone.
[[nodiscard]] bool identities(Kind kind, std::vector<Report>& out, std::string& error);
// The identities of a `security find-identity -v` listing that sign `kind`: name in `signer`, team, SHA-1 in `digest`.
[[nodiscard]] std::vector<Report> parse_identities(Kind kind, std::string_view listing);
// The identities `wanted` names: its SHA-1, else its exact name, else every name that contains it; one hit is the identity.
[[nodiscard]] std::vector<Report> match_identity(const std::vector<Report>& all, std::string_view wanted);
// The one identity of `all` that `wanted` names (match_identity); none or two are refused with the listing's command and count.
[[nodiscard]] bool choose_identity(Kind kind, const std::vector<Report>& all, std::string_view wanted, Report& found, std::string& error);
// The APK signature schemes of a kind as Report::schemes: a package v2 and v3, a bundle v1.
[[nodiscard]] std::uint8_t android_schemes(Kind kind, int min_sdk) noexcept;

// The environment variable that names the identity of an Apple or Windows kind (empty for an Android kind); the caller reads it.
[[nodiscard]] std::string_view identity_variable(Kind kind) noexcept;
// JAGE_NOTARY_KEYCHAIN_PROFILE: the name of the keychain item notarytool store-credentials made, never the credential.
[[nodiscard]] std::string_view notary_profile_variable() noexcept;
// JAGE_NOTARY_KEYCHAIN: optional keychain file passed to notarytool --keychain when the profile is not in the default keychain.
[[nodiscard]] std::string_view notary_keychain_variable() noexcept;
[[nodiscard]] std::string_view kind_name(Kind kind) noexcept;
[[nodiscard]] std::string_view mode_name(Mode mode) noexcept;
[[nodiscard]] std::string_view revocation_name(Revocation revocation) noexcept;

namespace detail {
struct ToolRun {
    int exit_code = -1;
    std::string output;       // both streams, stdout first
    std::string stdout_text;  // stdout alone
};
// A tool run's time limit: 300 s, and for a run that reads an artefact one more second per 8 MiB of it (tool_seconds).
inline constexpr int kToolSeconds = 300;
[[nodiscard]] int tool_seconds(std::uint64_t bytes) noexcept;
// The variables a tool's run replaces or adds (platform::run_process).
using Environment = std::span<const std::pair<std::string, std::string>>;
// Runs a vendor tool without a shell: false when it does not start or outlives `seconds`; the exit code is the caller's to judge.
[[nodiscard]] bool start(std::string_view tool, std::string_view program, std::span<const std::string> args, ToolRun& run, std::string& error, int seconds = kToolSeconds,
                         Environment environment = {});
// The SHA-256 of a DER certificate's SubjectPublicKeyInfo as lower-case hex; empty when the bytes are no certificate.
[[nodiscard]] std::string public_key_sha256(std::span<const std::uint8_t> der);
// The java argument vector of apksigner for a checked Android request and its keystore; the suite pins it.
[[nodiscard]] std::vector<std::string> android_signer_arguments(const Request& request, std::string_view keystore);
// The jarsigner argument vector of a checked Android bundle request and its keystore (Google's documented command); the suite pins it.
[[nodiscard]] std::vector<std::string> android_jarsigner_arguments(const Request& request, std::string_view keystore);
// What a signer's run replaces: the manifest signing seed, the JVM's option variables and every password variable but the ones it reads.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> android_signer_environment(const Request& request, bool reads_passwords);
// The signtool argument vector of a checked Windows request; the suite pins it.
[[nodiscard]] std::vector<std::string> windows_signer_arguments(const Request& request);
}  // namespace detail

}  // namespace jage::build::codesign

JAGE_FP_STRICT_END
