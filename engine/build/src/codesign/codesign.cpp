// The signing component's requests, refusals and tool runs; each family's calls are in its own file (manual 28, "Platform signatures").
#include <algorithm>

#include "internal.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::codesign {
namespace detail {

bool on(std::string_view system) noexcept { return core::platform_descriptor::kName == system; }
bool apple_kind(Kind k) noexcept { return k == Kind::AppleCode || k == Kind::AppleBundle || k == Kind::AppleInstaller || k == Kind::AppleDiskImage; }
bool android_kind(Kind k) noexcept { return k == Kind::AndroidPackage || k == Kind::AndroidBundle; }

bool is_sha1(std::string_view s) noexcept {
    return s.size() == 40 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
}

std::string upper_hex(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    return out;
}

std::string trimmed(std::string_view s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.remove_suffix(1);
    while (!s.empty() && (s.front() == '\n' || s.front() == ' ')) s.remove_prefix(1);
    return std::string(s);
}

std::vector<std::string_view> lines_of(std::string_view text) {
    std::vector<std::string_view> out;
    while (!text.empty()) {
        const std::size_t at = text.find('\n');
        std::string_view line = text.substr(0, at);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
        if (at == std::string_view::npos) break;
        text.remove_prefix(at + 1);
    }
    return out;
}

std::string value_of(std::string_view text, std::string_view key) {
    for (std::string_view line : lines_of(text)) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.starts_with(key)) return trimmed(line.substr(key.size()));
    }
    return {};
}

std::string last_value_of(std::string_view text, std::string_view key) {
    std::string found;
    for (std::string_view line : lines_of(text)) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.starts_with(key)) found = trimmed(line.substr(key.size()));
    }
    return found;
}

std::vector<std::string> last_run_of(std::string_view text, std::string_view key) {
    std::vector<std::string> run;
    bool in_run = false;
    for (std::string_view line : lines_of(text)) {
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        const bool hit = line.starts_with(key);
        if (hit && !in_run) run.clear();
        if (hit) run.push_back(trimmed(line.substr(key.size())));
        in_run = hit;
    }
    return run;
}

bool one_line_path(std::string_view path, std::string& error) {
    if (path.find_first_of("\r\n") == std::string_view::npos) return true;
    error = "a path with a line break is refused: the signing tools write the path on a line of their own, beside the lines their verdict is read from";
    return false;
}

std::string operand(std::string_view path) { return path.starts_with("-") ? "./" + std::string(path) : std::string(path); }

bool start(std::string_view tool, std::string_view program, std::span<const std::string> args, ToolRun& out, std::string& error, int seconds, Environment environment) {
    out = ToolRun{};
    const std::vector<std::string_view> views(args.begin(), args.end());
    // a vendor tool writes no steps, so the watch's stall is the run's time limit: a keychain prompt nobody answers ends
    platform::ProcessWatch watch;
    watch.progress_file = platform::temp_sibling(platform::join(platform::process_temp_directory(), "jage-codesign.steps"));
    watch.stall_ms = static_cast<std::int64_t>(seconds) * 1000;
    watch.stacks_file = platform::stood_child_stacks(platform::file_name(program));
    platform::ProcessResult r;
    const bool started = platform::run_watched(platform::ProgramClass::Toolchain, program, views, watch, r, {}, environment);
    (void)platform::remove_file(watch.progress_file);
    if (!started) { error = std::string(tool) + " (" + std::string(program) + ") does not start"; return false; }
    out.exit_code = r.exit_code;
    out.output = r.stdout_text + r.stderr_text;
    out.stdout_text = std::move(r.stdout_text);
    if (r.stalled) {
        const std::string text = trimmed(out.output);
        const std::vector<std::string_view> lines = lines_of(text);
        error = std::string(tool) + " did not end within " + std::to_string(seconds) + " s and was stopped" + (lines.empty() ? std::string(", without output") : ", its last line: " + std::string(lines.back())) +
                "; a locked keychain or a certificate store that asks for a person waits for an answer" +
                (r.stacks_file.empty() ? std::string() : "; the stacks of its threads are in " + r.stacks_file);
        return false;
    }
    return true;
}

int tool_seconds(std::uint64_t bytes) noexcept {
    constexpr std::uint64_t kBytesPerSecond = 8ull << 20;
    const std::uint64_t extra = bytes / kBytesPerSecond;
    return extra > 86400u ? kToolSeconds + 86400 : kToolSeconds + static_cast<int>(extra);
}

std::uint64_t artefact_bytes(std::string_view path) {
    if (!platform::is_directory(path)) {
        platform::FileInfo info;
        return platform::stat(path, info) ? info.size : 0;
    }
    std::uint64_t total = 0;
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(path, entries)) return 0;
    for (const platform::FileInfo& e : entries) {
        if (e.link) continue;
        total += e.directory ? artefact_bytes(platform::join(path, e.name)) : e.size;
    }
    return total;
}

namespace {

// One DER element at `at`: its tag, where its contents start and how long they are; false when the bytes end first.
bool der_element(std::span<const std::uint8_t> d, std::size_t at, std::uint8_t& tag, std::size_t& body, std::size_t& length) {
    if (at + 2 > d.size()) return false;
    tag = d[at];
    std::size_t n = d[at + 1];
    body = at + 2;
    if ((n & 0x80u) != 0) {
        const std::size_t bytes = n & 0x7fu;
        if (bytes == 0 || bytes > 4 || body + bytes > d.size()) return false;
        n = 0;
        for (std::size_t k = 0; k < bytes; ++k) n = (n << 8) | d[body + k];
        body += bytes;
    }
    length = n;
    return body + length <= d.size();
}

}  // namespace

std::string public_key_sha256(std::span<const std::uint8_t> der) {
    std::uint8_t tag = 0;
    std::size_t body = 0, length = 0, tbs = 0, tbs_length = 0;
    // Certificate SEQUENCE, then TBSCertificate SEQUENCE
    if (!der_element(der, 0, tag, body, length) || tag != 0x30 || !der_element(der, body, tag, tbs, tbs_length) || tag != 0x30) return {};
    std::size_t at = tbs;
    if (!der_element(der, at, tag, body, length)) return {};
    if (tag == 0xa0) at = body + length;  // [0] version
    // serial, signature algorithm, issuer, validity, subject, then the SubjectPublicKeyInfo
    for (int k = 0; k < 5; ++k) {
        if (!der_element(der, at, tag, body, length)) return {};
        at = body + length;
    }
    if (at >= tbs + tbs_length || !der_element(der, at, tag, body, length) || tag != 0x30) return {};
    return core::sha256(der.subspan(at, body + length - at)).hex();
}

bool run(std::string_view tool, std::string_view program, std::span<const std::string> args, ToolRun& out, std::string& error, int seconds, Environment environment) {
    if (!start(tool, program, args, out, error, seconds, environment)) return false;
    if (out.exit_code == 0) return true;
    std::string tail = trimmed(out.output);
    if (tail.size() > 2000) tail = "..." + tail.substr(tail.size() - 2000);
    error = std::string(tool) + " failed with exit code " + std::to_string(out.exit_code) + (tail.empty() ? std::string() : ":\n" + tail);
    return false;
}

}  // namespace detail

namespace {

using detail::android_kind;
using detail::apple_kind;

// The first field of a block that differs from its default, for the refusal's text.
std::string differing(const AppleOptions& o) {
    const AppleOptions d;
    if (o.hardened != d.hardened) return "hardened";
    if (o.timestamp != d.timestamp) return "timestamp";
    if (o.entitlements != d.entitlements) return "entitlements";
    if (o.identifier != d.identifier) return "identifier";
    return "nested";
}
std::string differing(const AndroidOptions& o) {
    const AndroidOptions d;
    if (o.key_alias != d.key_alias) return "key_alias";
    if (!(o.store_password == d.store_password)) return "store_password";
    if (!(o.key_password == d.key_password)) return "key_password";
    if (o.min_sdk != d.min_sdk) return "min_sdk";
    if (o.java != d.java) return "java";
    if (o.apksigner_jar != d.apksigner_jar) return "apksigner_jar";
    if (o.keytool != d.keytool) return "keytool";
    return "jarsigner";
}

std::string differing(const WindowsOptions& o) {
    const WindowsOptions d;
    if (o.timestamp != d.timestamp) return "timestamp";
    if (o.timestamp_url != d.timestamp_url) return "timestamp_url";
    return "trust_anchor";
}

bool foreign_block(const Request& q, std::string& error) {
    const std::string kind(kind_name(q.kind));
    if (!apple_kind(q.kind) && !(q.apple == AppleOptions{})) { error = kind + " takes no apple options: " + differing(q.apple); return false; }
    if (q.kind != Kind::WindowsImage && !(q.windows == WindowsOptions{})) { error = kind + " takes no windows options: " + differing(q.windows); return false; }
    if (!android_kind(q.kind) && !(q.android == AndroidOptions{})) { error = kind + " takes no android options: " + differing(q.android); return false; }
    return true;
}

bool identity_form(const Request& q, std::string& error) {
    const std::string_view id = q.identity;
    const bool android_form = id == kDebugKey || id.starts_with("keystore:");
    const bool windows_form = id.starts_with("thumbprint:");
    if (id.empty() && !android_kind(q.kind)) {
        error = "no signing identity: set " + std::string(identity_variable(q.kind)) + " or sign the dry run (" + std::string(kDryRun) + ")";
        return false;
    }
    if (apple_kind(q.kind) && (android_form || windows_form)) { error = "an Apple signature takes -, dry-run, or a certificate's name or SHA-1"; return false; }
    if (q.kind == Kind::WindowsImage && !(id.starts_with("thumbprint:") && detail::is_sha1(id.substr(11))) && id != kDryRun) {
        error = "a Windows signature takes thumbprint:<sha1> or dry-run";
        return false;
    }
    if (android_kind(q.kind)) {
        if (id == kDryRun) {
            error = "an Android package has no dry run: the identity debug signs with the debug key, and keystore:<file> with a key made by keytool is the release path itself";
            return false;
        }
        if (id != kDebugKey && !(id.starts_with("keystore:") && id.size() > 9)) { error = "an Android package is signed with the identity debug or keystore:<file>"; return false; }
    }
    return true;
}

}  // namespace

bool check_identity_form(const Request& q, std::string& error) { return foreign_block(q, error) && identity_form(q, error); }

bool check_identity(const Request& q, std::string& error) {
    if (!check_identity_form(q, error)) return false;
    if (apple_kind(q.kind)) return detail::check_apple_identity(q, error);
    if (android_kind(q.kind)) return detail::check_android_identity(q, error);
    return detail::check_windows_identity(q, error);
}

bool check(const Request& q, std::string& error) {
    if (!check_identity(q, error)) return false;
    if (q.path.empty() || !platform::exists(q.path)) { error = "nothing to sign at " + q.path; return false; }
    if (android_kind(q.kind)) {
        if (q.out.empty() || platform::normalize(q.out) == platform::normalize(q.path)) { error = "an Android package is signed into a second file: give out, another path than the input"; return false; }
        return detail::check_android(q, error);
    }
    if (!q.out.empty()) { error = std::string(kind_name(q.kind)) + " is signed in place: out must be empty"; return false; }
    return !apple_kind(q.kind) || detail::check_apple(q, error);
}

bool sign(const Request& q, Report& report, std::string& error) {
    report = Report{};
    if (!detail::one_line_path(q.path, error) || !detail::one_line_path(q.out, error)) return false;
    if (!check(q, error)) return false;
    if (apple_kind(q.kind)) return detail::sign_apple(q, report, error);
    if (android_kind(q.kind)) return detail::sign_android(q, report, error);
    return detail::sign_windows(q, report, error);
}

bool verify(std::string_view path, Kind kind, Report& report, std::string& error, std::span<const std::uint8_t> trust_anchor) {
    report = Report{};
    if (!detail::one_line_path(path, error)) return false;
    if (!trust_anchor.empty() && kind != Kind::WindowsImage) {
        error = "a trust anchor applies to Windows images only";
        return false;
    }
    if (android_kind(kind)) {
        error = "an Android signature is checked by the vendor's verifier in the tests android.apk and android.aab, by a device at install and by Google Play at upload";
        return false;
    }
    if (kind == Kind::WindowsImage) return detail::verify_windows(path, trust_anchor, report, error);
    return detail::verify_apple(path, kind, report, error);
}

Verdict verify_requirement(std::string_view path, Kind kind, std::string_view requirement, std::string& why) {
    why.clear();
    if (!detail::one_line_path(path, why)) return Verdict::Refused;
    if (kind != Kind::AppleCode && kind != Kind::AppleBundle) { why = "a requirement is checked on Apple code or a bundle"; return Verdict::ToolFailed; }
    return detail::verify_requirement_apple(path, kind, requirement, why);
}

Verdict gatekeeper_accepts(std::string_view path, std::string& why) {
    why.clear();
    if (!detail::one_line_path(path, why)) return Verdict::Refused;
    return detail::gatekeeper_apple(path, why);
}

std::string developer_id_requirement(std::string_view team) {
    const bool plain = !team.empty() && std::all_of(team.begin(), team.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
    if (!plain) return {};
    return "anchor apple generic and certificate 1[field.1.2.840.113635.100.6.2.6] exists and certificate leaf[field.1.2.840.113635.100.6.1.13] exists and certificate leaf[subject.OU] = \"" +
           std::string(team) + "\"";
}

bool notarize(std::string_view container, std::string_view profile, Report& report, std::string& error, std::string_view keychain) {
    report = Report{};
    if (!detail::one_line_path(container, error)) return false;
    if (!keychain.empty() && !detail::one_line_path(keychain, error)) return false;
    const std::string_view ext = platform::extension(container);
    const bool apple_container = platform::is_directory(container) ? ext == ".app" : ext == ".pkg" || ext == ".dmg" || ext == ".zip";
    // the dry run refuses what the release path refuses
    if (!apple_container) {
        error = "notarisation is Apple's: " + std::string(container) + " is no Apple bundle, package or image";
        return false;
    }
    if (!platform::exists(container)) { error = "nothing to notarise at " + std::string(container); return false; }
    if (!keychain.empty() && !platform::exists(keychain)) { error = "no notary keychain file at " + std::string(keychain); return false; }
    return detail::notarize_apple(container, profile, keychain, report, error);
}

bool identities(Kind kind, std::vector<Report>& out, std::string& error) {
    out.clear();
    if (android_kind(kind)) return detail::android_identities(out, error);
    if (kind == Kind::WindowsImage) return detail::windows_identities(out, error);
    return detail::apple_identities(kind, out, error);
}

std::vector<Report> parse_identities(Kind kind, std::string_view listing) {
    std::vector<Report> out;
    const bool installer = kind == Kind::AppleInstaller;
    // `  1) <SHA-1> "<name>"`
    for (std::string_view line : detail::lines_of(listing)) {
        const std::size_t paren = line.find(") ");
        if (paren == std::string_view::npos || line.find('"') == std::string_view::npos) continue;
        line.remove_prefix(paren + 2);
        const std::string_view hash = line.substr(0, line.find(' '));
        const std::size_t q1 = line.find('"'), q2 = line.rfind('"');
        if (!detail::is_sha1(hash) || q2 <= q1) continue;
        Report id;
        id.signer = std::string(line.substr(q1 + 1, q2 - q1 - 1));
        if (installer != id.signer.starts_with("Developer ID Installer:")) continue;
        id.digest = detail::upper_hex(hash);
        const std::size_t open = id.signer.rfind('('), close = id.signer.rfind(')');
        if (open != std::string::npos && close == id.signer.size() - 1 && close > open + 1) id.team = id.signer.substr(open + 1, close - open - 1);
        out.push_back(std::move(id));
    }
    return out;
}

std::vector<Report> match_identity(const std::vector<Report>& all, std::string_view wanted) {
    std::vector<Report> hits;
    if (wanted.empty()) return hits;
    if (detail::is_sha1(wanted)) {
        for (const Report& r : all) if (r.digest == detail::upper_hex(wanted)) hits.push_back(r);
        if (!hits.empty()) return hits;
    }
    for (const Report& r : all) if (r.signer == wanted) hits.push_back(r);
    if (hits.empty())
        for (const Report& r : all) if (r.signer.find(wanted) != std::string::npos) hits.push_back(r);
    return hits;
}

bool choose_identity(Kind kind, const std::vector<Report>& all, std::string_view wanted, Report& found, std::string& error) {
    const std::vector<Report> hits = match_identity(all, wanted);
    const std::string command = std::string("security find-identity -v") + (kind == Kind::AppleInstaller ? "" : " -p codesigning");
    const std::string where = command + " lists " + std::to_string(all.size()) + (all.size() == 1 ? " identity; " : " identities; ") + command + " shows them";
    if (hits.empty()) { error = "\"" + std::string(wanted) + "\" is no signing identity of this Mac for " + std::string(kind_name(kind)) + " (" + where + ")"; return false; }
    if (hits.size() > 1) { error = "\"" + std::string(wanted) + "\" names " + std::to_string(hits.size()) + " identities: give the SHA-1 of one (" + where + ")"; return false; }
    found = hits.front();
    // productsign takes a name: one that another certificate of the keychain carries too would let the tool choose
    if (kind == Kind::AppleInstaller) {
        const auto same = std::count_if(all.begin(), all.end(), [&](const Report& r) { return r.signer == found.signer; });
        if (same > 1) {
            error = "\"" + found.signer + "\" is the name of " + std::to_string(same) + " installer identities, and productsign takes the name: remove the expired or older certificate from the keychain";
            return false;
        }
    }
    return true;
}

std::uint8_t android_schemes(Kind kind, int) noexcept {
    if (kind == Kind::AndroidPackage) return 0b110;
    if (kind == Kind::AndroidBundle) return 0b001;
    return 0;
}

std::string_view kind_name(Kind kind) noexcept {
    switch (kind) {
        case Kind::AppleCode: return "Apple code";
        case Kind::AppleBundle: return "an Apple bundle";
        case Kind::AppleInstaller: return "an Apple installer package";
        case Kind::AppleDiskImage: return "an Apple disk image";
        case Kind::WindowsImage: return "a Windows image";
        case Kind::AndroidPackage: return "an Android package";
        case Kind::AndroidBundle: return "an Android App Bundle";
    }
    return "unknown";
}

std::string_view mode_name(Mode mode) noexcept {
    switch (mode) {
        case Mode::Release: return "release";
        case Mode::Local: return "local";
        case Mode::DryRun: return "dry-run";
    }
    return "unknown";
}

std::string_view revocation_name(Revocation revocation) noexcept {
    switch (revocation) {
        case Revocation::NotChecked: return "not checked";
        case Revocation::Good: return "good";
        case Revocation::Revoked: return "revoked";
        case Revocation::Unknown: return "unknown";
    }
    return "unknown";
}

std::string_view identity_variable(Kind kind) noexcept {
    if (kind == Kind::AppleInstaller) return "JAGE_APPLE_INSTALLER_IDENTITY";
    if (kind == Kind::WindowsImage) return "JAGE_WINDOWS_SIGN";
    if (android_kind(kind)) return {};
    return "JAGE_APPLE_SIGN_IDENTITY";
}

std::string_view notary_profile_variable() noexcept { return "JAGE_NOTARY_KEYCHAIN_PROFILE"; }
std::string_view notary_keychain_variable() noexcept { return "JAGE_NOTARY_KEYCHAIN"; }

}  // namespace jage::build::codesign
