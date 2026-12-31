// Apple's signatures: codesign, productsign, pkgutil, hdiutil, spctl, and notarytool and stapler through xcrun (manual 28, "Platform signatures").
#include <algorithm>
#include <array>
#include <chrono>

#include "internal.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"

namespace jage::build::codesign::detail {
namespace {

constexpr std::string_view kCodesign = "/usr/bin/codesign", kProductsign = "/usr/bin/productsign", kPkgutil = "/usr/sbin/pkgutil", kHdiutil = "/usr/bin/hdiutil",
                           kSecurity = "/usr/bin/security", kSpctl = "/usr/sbin/spctl", kXcrun = "/usr/bin/xcrun", kDitto = "/usr/bin/ditto";
// the bare key, which iOS profiles carry and which the macOS key com.apple.security.get-task-allow contains
constexpr std::string_view kGetTaskAllow = "get-task-allow";
constexpr std::string_view kTaskAllowRule = "only an iOS development signature, an Apple Development identity with a development profile, carries it; "
                                            "Developer ID, App Store and ad hoc distribution signatures and --release builds refuse it (manual 28, \"Platform signatures\")";
constexpr int kNotarySeconds = 2 * 3600 + 15 * 60;  // notarytool's own --timeout 2h and its upload

// An entitlements file grants get-task-allow unless every key naming it is followed by <false/>; a form not read as XML counts as granting.
bool grants_task_allow(std::string_view text) {
    for (std::size_t at = text.find(kGetTaskAllow); at != std::string_view::npos; at = text.find(kGetTaskAllow, at + 1)) {
        std::size_t v = text.find("</key>", at);
        if (v == std::string_view::npos) return true;
        v = text.find_first_not_of(" \t\r\n", v + 6);
        if (v == std::string_view::npos || !text.substr(v).starts_with("<false/>")) return true;
    }
    return false;
}

double seconds_since(std::chrono::steady_clock::time_point at) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - at).count(); }

bool development_name(std::string_view name) { return name.starts_with("Apple Development:") || name.starts_with("iPhone Developer:"); }

// Nested code is named relative to the bundle; check_apple has refused every other form.
std::string nested_path(std::string_view bundle, std::string_view n) { return platform::normalize(platform::join(bundle, n)); }

std::string text_of(const core::json::Value& v, std::string_view key) {
    const core::json::Value* m = v.find(key);
    return m != nullptr && m->type() == core::json::Type::String ? m->as_string() : std::string();
}

// "Developer ID Application: Name (TEAMID1234)" gives TEAMID1234.
std::string team_of(std::string_view name) {
    const std::size_t open = name.rfind('('), close = name.rfind(')');
    return open != std::string_view::npos && close == name.size() - 1 && close > open + 1 ? std::string(name.substr(open + 1, close - open - 1)) : std::string();
}

bool tool_present(std::string_view tool, std::string& error) {
    if (platform::exists(tool)) return true;
    error = std::string(tool) + " is missing: Apple's signing tools come with macOS and Xcode's command line tools (xcode-select --install)";
    return false;
}

// <xcode-select -p>/usr/bin/<tool> when that file is there; empty otherwise, without asking xcrun.
std::string developer_tool(std::string_view tool) {
    ToolRun r;
    std::string ignored;
    const std::array<std::string, 1> args{"-p"};
    if (!platform::exists("/usr/bin/xcode-select") || !start("xcode-select", "/usr/bin/xcode-select", args, r, ignored) || r.exit_code != 0) return {};
    const std::string text = trimmed(r.stdout_text);
    const std::vector<std::string_view> lines = lines_of(text);
    if (lines.size() != 1) return {};
    const std::string file = platform::join(std::string(lines[0]), "usr/bin/" + std::string(tool));
    return platform::exists(file) ? file : std::string();
}

// notarytool and stapler belong to Xcode, which xcrun finds.
bool xcode_tool(std::string_view tool, std::string& error) {
    if (!tool_present(kXcrun, error)) return false;
    const std::array<std::string, 2> args{"--find", std::string(tool)};
    ToolRun r;
    if (!start("xcrun", kXcrun, args, r, error)) return false;
    if (r.exit_code == 0) return true;
    error = std::string(tool) + " is not found by xcrun: it comes with Xcode 13 or newer (xcode-select -p names the Xcode in use)";
    return false;
}

std::string changed_files(std::string_view output) {
    std::string out;
    for (const std::string_view line : lines_of(output))
        if (line.starts_with("file modified:") || line.starts_with("file added:") || line.starts_with("file missing:")) out += (out.empty() ? "" : "; ") + std::string(line);
    return out;
}

// One certificate for a name or a SHA-1: a name two certificates share never lets the tool choose.
bool resolve_identity(Kind kind, std::string_view wanted, Report& found, std::string& error) {
    std::vector<Report> all;
    return apple_identities(kind, all, error) && choose_identity(kind, all, wanted, found, error);
}

// The leaf certificate of a code signature: its key's SHA-256; empty for an ad hoc signature or when codesign hands out none.
std::string leaf_key(std::string_view path) {
    const std::string prefix = platform::temp_sibling(platform::join(platform::process_temp_directory(), "jage-codesign-certificate"));
    const std::array<std::string, 3> args{"-d", "--extract-certificates=" + prefix, operand(path)};
    ToolRun r;
    std::string ignored;
    std::string key;
    std::vector<std::uint8_t> der;
    if (start("codesign", kCodesign, args, r, ignored) && r.exit_code == 0 && platform::read_file(prefix + "0", der)) key = public_key_sha256(der);
    for (int k = 0; k < 8 && platform::exists(prefix + std::to_string(k)); ++k) (void)platform::remove_file(prefix + std::to_string(k));
    return key;
}

bool codesign_one(const Request& q, std::string_view path, std::string_view identity, bool outer, Report& report, std::string& error) {
    const bool adhoc = identity == kAdHoc;
    const bool code = q.kind == Kind::AppleCode || q.kind == Kind::AppleBundle;
    std::vector<std::string> args{"--force", "--sign", std::string(identity)};
    const int seconds = tool_seconds(artefact_bytes(path));
    args.emplace_back(q.apple.timestamp && !adhoc ? "--timestamp" : "--timestamp=none");
    if (code && q.apple.hardened) args.insert(args.end(), {"--options", "runtime"});
    if (outer && !q.apple.entitlements.empty()) args.insert(args.end(), {"--entitlements", q.apple.entitlements, "--generate-entitlement-der"});
    if (outer && !q.apple.identifier.empty()) args.insert(args.end(), {"--identifier", q.apple.identifier});
    args.push_back(operand(path));
    ToolRun r;
    if (!run("codesign", kCodesign, args, r, error, seconds)) return false;
    report.steps.push_back("sign " + std::string(path));
    return true;
}

// An existing package is signed into a sibling file that then replaces it: productbuild signs only while it builds.
bool sign_installer(const Request& q, std::string_view name, Report& report, std::string& error) {
    if (!tool_present(kProductsign, error)) return false;
    const std::string signed_copy = q.path + ".signing";
    // productsign's --sign takes the identity's name (man productsign); resolve_identity made sure no other certificate carries it
    std::vector<std::string> args{"--sign", std::string(name), q.apple.timestamp ? "--timestamp" : "--timestamp=none"};
    args.insert(args.end(), {operand(q.path), operand(signed_copy)});
    ToolRun r;
    if (!run("productsign", kProductsign, args, r, error, tool_seconds(artefact_bytes(q.path)))) { (void)platform::remove_file(signed_copy); return false; }
    if (!platform::replace_file(signed_copy, q.path)) { error = "cannot replace " + q.path + " with its signed copy"; return false; }
    report.steps.push_back("sign " + q.path);
    return true;
}

}  // namespace

bool check_apple_identity(const Request& q, std::string& error) {
    const bool code = q.kind == Kind::AppleCode || q.kind == Kind::AppleBundle;
    if (q.kind == Kind::AppleInstaller) {
        if (q.identity == kAdHoc) { error = "an installer package has no ad hoc signature: pass a Developer ID Installer identity or dry-run"; return false; }
        const AppleOptions d;
        if (q.apple.hardened != d.hardened || !q.apple.entitlements.empty() || !q.apple.identifier.empty() || !q.apple.nested.empty()) {
            error = "an installer package takes no hardened runtime, entitlements, identifier or nested code";
            return false;
        }
    }
    if (!q.apple.nested.empty() && q.kind != Kind::AppleBundle) { error = "nested code is signed inside a bundle; " + std::string(kind_name(q.kind)) + " holds none"; return false; }
    if (!q.apple.entitlements.empty()) {
        if (!code) { error = "entitlements belong to code, not to " + std::string(kind_name(q.kind)); return false; }
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(q.apple.entitlements, bytes)) { error = "no entitlements file at " + q.apple.entitlements; return false; }
        if (grants_task_allow(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()))) {
            const std::string_view id = q.identity;
            const bool name = id != kDryRun && id != kAdHoc && !is_sha1(id);
            const char* why = !q.apple.development || q.kind != Kind::AppleBundle ? "this is no iOS development signature"
                            : id == kAdHoc                                    ? "an ad hoc signature has no development profile"
                            : name && !development_name(id)                   ? "the identity is no Apple Development one"
                                                                              : nullptr;
            if (why != nullptr) {
                error = q.apple.entitlements + " grants get-task-allow, which lets any debugger attach, and " + why + ": " + std::string(kTaskAllowRule);
                return false;
            }
        }
    }
    // an ad hoc request off a Mac passes: sign() reports it skipped, as a bundle laid out on another host
    if (q.identity == kAdHoc || on("macos")) return true;
    error = "an Apple signature is made on macOS: sign it on a Mac";
    return false;
}

bool check_apple(const Request& q, std::string& error) {
    if (q.apple.development && platform::exists(platform::join(q.path, "Contents/Info.plist"))) {
        error = q.path + " is a macOS bundle: a development signature is an iOS bundle's, and a macOS bundle never carries get-task-allow";
        return false;
    }
    const std::string root = platform::resolved_path(q.path);
    for (const std::string& n : q.apple.nested) {
        // relative to the bundle, no ".." out of it, no link on the way or at the end that resolves outside it
        std::string inner, why;
        if (!platform::path_inside(root, n, inner, why)) { error = "nested code " + n + " lies outside " + q.path + ": " + why; return false; }
        if (!platform::exists(inner)) { error = "nested code " + n + " does not exist in " + q.path; return false; }
    }
    return true;
}

bool sign_apple(const Request& q, Report& report, std::string& error) {
    const bool dry = q.identity == kDryRun, adhoc = q.identity == kAdHoc;
    report.mode = dry ? Mode::DryRun : adhoc ? Mode::Local : Mode::Release;
    if (!on("macos")) { report.skipped = "codesign runs on macOS only: sign " + q.path + " on a Mac"; return true; }
    std::string identity(kAdHoc);
    if (!dry && !adhoc) {
        Report found;
        if (!resolve_identity(q.kind, q.identity, found, error)) return false;
        if (q.apple.development && !development_name(found.signer)) {
            error = "the identity " + found.signer + " is no Apple Development one, and a development signature carries get-task-allow: " + std::string(kTaskAllowRule);
            return false;
        }
        identity = q.kind == Kind::AppleInstaller ? found.signer : found.digest;
        report.signer = found.signer;
        report.team = found.team;
    }
    if (q.kind == Kind::AppleInstaller) {
        if (!tool_present(kPkgutil, error)) return false;
        // the package's structure is read in either mode; only a certificate signs it
        const std::array<std::string, 2> check{"--payload-files", operand(q.path)};
        ToolRun r;
        if (!run("pkgutil", kPkgutil, check, r, error, tool_seconds(artefact_bytes(q.path)))) return false;
        report.steps.push_back("structure " + q.path);
        if (dry) { report.skipped = "a dry run leaves an installer package unsigned"; return true; }
        if (!sign_installer(q, identity, report, error)) return false;
    } else {
        if (!tool_present(kCodesign, error)) return false;
        for (const std::string& n : q.apple.nested)
            if (!codesign_one(q, nested_path(q.path, n), identity, false, report, error)) return false;
        if (!codesign_one(q, q.path, identity, true, report, error)) return false;
    }
    if (q.kind == Kind::AppleDiskImage) {
        if (!tool_present(kHdiutil, error)) return false;
        const std::array<std::string, 3> args{"verify", "-quiet", operand(q.path)};
        ToolRun r;
        if (!run("hdiutil", kHdiutil, args, r, error, tool_seconds(artefact_bytes(q.path)))) return false;
        report.steps.push_back("structure " + q.path);
    }
    Report checked;
    if (!verify_apple(q.path, q.kind, checked, error)) return false;
    report.steps.push_back("verify " + q.path);
    if (report.signer.empty()) report.signer = checked.signer;
    if (report.team.empty()) report.team = checked.team;
    report.issuer = checked.issuer;
    report.key = checked.key;
    report.digest = checked.digest;
    report.timestamped = checked.timestamped;
    return true;
}

bool verify_apple(std::string_view path, Kind kind, Report& report, std::string& error) {
    if (!on("macos")) { error = "an Apple signature is verified on macOS: verify " + std::string(path) + " on a Mac"; return false; }
    if (!platform::exists(path)) { error = "nothing to verify at " + std::string(path); return false; }
    ToolRun r;
    const int seconds = tool_seconds(artefact_bytes(path));
    if (kind == Kind::AppleInstaller) {
        if (!tool_present(kPkgutil, error)) return false;
        const std::array<std::string, 2> args{"--check-signature", operand(path)};
        if (!start("pkgutil", kPkgutil, args, r, error, seconds)) return false;
        if (r.exit_code != 0 || r.output.find("Status: no signature") != std::string::npos) {
            error = std::string(path) + " carries no valid installer signature: " + value_of(r.output, "Status:");
            return false;
        }
        // the chain from the leaf up: "1. <leaf>", "2. <its issuer>"; pkgutil prints no key
        report.signer = value_of(r.output, "1. ");
        report.issuer = value_of(r.output, "2. ");
        report.team = team_of(report.signer);
        report.timestamped = r.output.find("Signed with a trusted timestamp") != std::string::npos;
    } else {
        if (!tool_present(kCodesign, error)) return false;
        std::vector<std::string> args{"--verify", "--strict", "--verbose=4"};
        if (kind == Kind::AppleBundle) args.emplace_back("--deep");
        args.push_back(operand(path));
        if (!start("codesign", kCodesign, args, r, error, seconds)) return false;
        if (r.exit_code != 0) {
            const std::string files = changed_files(r.output);
            const std::string text = trimmed(r.output);
            const std::vector<std::string_view> lines = lines_of(text);
            error = std::string(path) + " fails its signature check: " + (files.empty() ? (lines.empty() ? std::string("no reason given") : std::string(lines.back())) : files);
            return false;
        }
        const std::array<std::string, 3> show{"--display", "--verbose=4", operand(path)};
        if (!run("codesign", kCodesign, show, r, error)) return false;
        const bool adhoc = r.output.find("Signature=adhoc") != std::string::npos;
        // the last run of Authority lines goes from the leaf up; lines a path or an identifier carries come before it
        const std::vector<std::string> chain = last_run_of(r.output, "Authority=");
        report.signer = adhoc ? std::string("ad hoc") : chain.empty() ? std::string() : chain[0];
        if (!adhoc) {
            if (chain.size() > 1) report.issuer = chain[1];
            report.key = leaf_key(path);
        }
        report.digest = last_value_of(r.output, "CDHash=");
        const std::string team = last_value_of(r.output, "TeamIdentifier=");
        report.team = team == "not set" ? std::string() : team;
        report.timestamped = !last_value_of(r.output, "Timestamp=").empty();
    }
    report.steps.push_back("verify " + std::string(path));
    // Gatekeeper's verdict and the stapled ticket matter for Developer ID signatures only; a bare Mach-O is assessed inside its container
    if (!report.signer.starts_with("Developer ID") || kind == Kind::AppleCode) return true;
    if (!tool_present(kSpctl, error)) return false;
    const std::string type = kind == Kind::AppleInstaller ? "install" : kind == Kind::AppleDiskImage ? "open" : "execute";
    std::vector<std::string> assess{"--assess", "--type", type, "--verbose=2"};
    if (kind == Kind::AppleDiskImage) assess.insert(assess.end(), {"--context", "context:primary-signature"});
    assess.push_back(operand(path));
    if (!start("spctl", kSpctl, assess, r, error)) return false;
    report.notarized = r.exit_code == 0 && r.output.find("Notarized Developer ID") != std::string::npos;
    // stapler only from a developer folder that holds it: xcrun's stub would ask a person to install the tools
    const std::string stapler = developer_tool("stapler");
    if (!stapler.empty()) {
        const std::array<std::string, 3> validate{"validate", "-q", operand(path)};
        if (!start("stapler", stapler, validate, r, error)) return false;
        report.stapled = r.exit_code == 0;
    } else {
        report.steps.push_back("stapler skipped: no developer folder holds it (xcode-select -p)");
    }
    error.clear();
    return true;
}

Verdict verify_requirement_apple(std::string_view path, Kind kind, std::string_view requirement, std::string& why) {
    if (!on("macos")) { why = "an Apple signature is verified on macOS"; return Verdict::ToolFailed; }
    if (requirement.empty()) { why = "no requirement to check"; return Verdict::Refused; }
    if (!platform::exists(path)) { why = "nothing to verify at " + std::string(path); return Verdict::Refused; }
    if (!tool_present(kCodesign, why)) return Verdict::ToolFailed;
    std::vector<std::string> args{"--verify", "--strict", "--verbose=4"};
    if (kind == Kind::AppleBundle) args.emplace_back("--deep");
    args.insert(args.end(), {"-R", "=" + std::string(requirement), operand(path)});
    ToolRun r;
    if (!start("codesign", kCodesign, args, r, why, tool_seconds(artefact_bytes(path)))) return Verdict::ToolFailed;
    if (r.exit_code == 0) return Verdict::Pass;
    // exit 3: a valid signature that does not meet the requirement; any other: the signature itself fails
    const std::string files = changed_files(r.output);
    const std::string text = trimmed(r.output);
    const std::vector<std::string_view> lines = lines_of(text);
    why = r.exit_code == 3 ? std::string("its signature does not meet the requirement ") + std::string(requirement)
                           : "it fails its signature check: " + (files.empty() ? (lines.empty() ? std::string("no reason given") : std::string(lines.back())) : files);
    return Verdict::Refused;
}

Verdict gatekeeper_apple(std::string_view path, std::string& why) {
    if (!on("macos")) { why = "Gatekeeper judges on macOS"; return Verdict::ToolFailed; }
    if (!tool_present(kSpctl, why)) return Verdict::ToolFailed;
    const std::array<std::string, 4> assess{"--assess", "--type", "execute", operand(path)};
    ToolRun r;
    if (!start("spctl", kSpctl, assess, r, why)) return Verdict::ToolFailed;
    if (r.exit_code == 0) return Verdict::Pass;
    why = "Gatekeeper (spctl --assess --type execute) rejects it with exit code " + std::to_string(r.exit_code) + ": it is not notarised, or its signature is no Developer ID";
    return Verdict::Refused;
}

std::string notary_error_detail(std::string_view output) {
    const auto clean_line = [](std::string_view raw) {
        std::string out;
        out.reserve(raw.size());
        for (const char ch : raw) {
            const auto c = static_cast<unsigned char>(ch);
            if (c == '\t') out.push_back(' ');
            else if (c >= 0x20 && c != 0x7f) out.push_back(ch);
        }
        return trimmed(out);
    };
    const std::string text = trimmed(output);
    const std::vector<std::string_view> lines = lines_of(text);
    for (const std::string_view line : lines) {
        const std::string cleaned = clean_line(line);
        if (cleaned.starts_with("Error:")) return cleaned;
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        const std::string cleaned = clean_line(*it);
        if (!cleaned.empty()) return cleaned;
    }
    return {};
}

bool notarize_apple(std::string_view container, std::string_view profile, std::string_view keychain, Report& report, std::string& error) {
    const std::string path(container);
    if (profile == kDryRun) {
        report.mode = Mode::DryRun;
        report.skipped = "a dry run submits nothing to Apple's notary service";
        return true;
    }
    if (!on("macos")) { error = "notarisation runs Apple's notarytool on macOS: notarise " + path + " on a Mac"; return false; }
    if (profile.empty()) { error = "no notary profile: set " + std::string(notary_profile_variable()) + " to the keychain item notarytool store-credentials made"; return false; }
    if (!xcode_tool("notarytool", error) || !xcode_tool("stapler", error)) return false;
    const bool bundle = platform::is_directory(path);
    const std::string_view ext = platform::extension(path);
    // a ticket staples to a bundle, a package or an image; a zip keeps it online only
    const bool stapleable = bundle || ext == ".pkg" || ext == ".dmg";
    std::string upload = path;
    ToolRun r;
    if (bundle) {
        if (!tool_present(kDitto, error)) return false;
        upload = platform::temp_sibling(platform::join(platform::process_temp_directory(), std::string(platform::file_name(path)))) + ".zip";
        const std::array<std::string, 5> zip{"-c", "-k", "--keepParent", operand(path), operand(upload)};
        if (!run("ditto", kDitto, zip, r, error, tool_seconds(artefact_bytes(path)))) return false;
    }
    const std::string name(profile), kc = keychain.empty() ? std::string() : operand(keychain);
    std::vector<std::string> submit{"notarytool", "submit", operand(upload), "--keychain-profile", name};
    if (!kc.empty()) { submit.emplace_back("--keychain"); submit.push_back(kc); }
    submit.insert(submit.end(), {"--wait", "--timeout", "2h", "--output-format", "json"});
    const auto submitted = std::chrono::steady_clock::now();
    const bool started = start("notarytool", kXcrun, submit, r, error, kNotarySeconds);
    report.notarize_seconds = seconds_since(submitted);
    if (bundle) (void)platform::remove_file(upload);
    if (!started) return false;
    core::json::Value answer;
    core::json::ParseError parse_error;
    // the JSON answer is on stdout; what the tool writes to stderr never reaches the parse
    const std::size_t brace = r.stdout_text.find('{');
    if (brace == std::string::npos || !core::json::parse(std::string_view(r.stdout_text).substr(brace), answer, parse_error) || answer.type() != core::json::Type::Object) {
        const std::string detail = notary_error_detail(r.output);
        error = "notarytool did not submit " + path + (detail.empty() ? std::string() : ": " + detail);
        return false;
    }
    const std::string id = text_of(answer, "id"), status = text_of(answer, "status");
    report.steps.push_back("notarize " + path);
    if (status != "Accepted") {
        error = "Apple's notary service did not accept " + path + (status.empty() ? std::string() : " (" + status + ")");
        if (id.empty()) return false;
        std::vector<std::string> log{"notarytool", "log", id, "--keychain-profile", name};
        if (!kc.empty()) { log.emplace_back("--keychain"); log.push_back(kc); }
        ToolRun l;
        std::string log_error;
        core::json::Value issues;
        const std::size_t at = start("notarytool", kXcrun, log, l, log_error) ? l.stdout_text.find('{') : std::string::npos;
        const core::json::Value* list = at != std::string::npos && core::json::parse(std::string_view(l.stdout_text).substr(at), issues, parse_error) ? issues.find("issues") : nullptr;
        if (list != nullptr && list->type() == core::json::Type::Array)
            for (const core::json::Value& issue : list->as_array()) error += "\n  " + text_of(issue, "path") + ": " + text_of(issue, "message");
        else error += "; xcrun notarytool log " + id + " --keychain-profile " + name + (kc.empty() ? std::string() : " --keychain " + kc) + " shows why";
        return false;
    }
    report.notarized = true;
    if (!stapleable) { report.skipped = "a ticket cannot be stapled to a zip: Gatekeeper fetches it online"; return true; }
    const auto stapling = std::chrono::steady_clock::now();
    const std::array<std::string, 3> staple{"stapler", "staple", operand(path)};
    if (!run("stapler", kXcrun, staple, r, error, tool_seconds(artefact_bytes(path)))) return false;
    const std::array<std::string, 3> validate{"stapler", "validate", operand(path)};
    if (!run("stapler", kXcrun, validate, r, error)) return false;
    report.staple_seconds = seconds_since(stapling);
    report.stapled = true;
    report.steps.push_back("staple " + path);
    return true;
}

bool apple_identities(Kind kind, std::vector<Report>& out, std::string& error) {
    out.clear();
    if (!on("macos")) { error = "Apple signing identities are in a Mac's keychain: list them on macOS"; return false; }
    if (!tool_present(kSecurity, error)) return false;
    const bool installer = kind == Kind::AppleInstaller;
    // the installer identities are hidden by -p codesigning
    std::vector<std::string> args{"find-identity", "-v"};
    if (!installer) args.insert(args.end(), {"-p", "codesigning"});
    ToolRun r;
    if (!run("security", kSecurity, args, r, error)) return false;
    out = parse_identities(kind, r.output);
    return true;
}

}  // namespace jage::build::codesign::detail
