// The iOS bundle's signature: Xcode's tools under a time limit, the identity and the provisioning profile checked, the signing component signs (manual 28, "iOS").
#include "ios_internal.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build::ios::detail {

std::string safe_path(std::string_view path) { return path.starts_with("-") ? "./" + std::string(path) : std::string(path); }

bool run_tool(std::string_view program, std::span<const std::string> args, int seconds, std::string_view check, ToolRun& out, std::string& error,
              const std::function<bool(std::string_view, const std::string&)>& echo, std::span<const std::string> environment, std::size_t keep) {
    ToolOptions o;
    o.client = true;
    o.echo = echo;
    o.keep = keep;
    for (const std::string& v : environment) {
        const std::size_t eq = v.find('=');
        o.environment.emplace_back(v.substr(0, eq), eq == std::string::npos ? std::string() : v.substr(eq + 1));
    }
    if (build::run_tool(platform::ProgramClass::Toolchain, program, args, seconds, out, error, o)) return true;
    error += "; " + std::string(check);
    return false;
}

bool check_signing(Variant variant, const Signing& s, std::string_view bundle, bool release, Identity& identity, Profile& profile, std::string& error) {
    identity = Identity{};
    const bool any = !s.identity.empty() || !s.profile.empty() || !s.team.empty();
    if (variant != Variant::Device) {
        if (any) { error = std::string(variant == Variant::Simulator ? "a simulator" : "a Mac Catalyst") + " bundle is signed ad hoc: --identity, --provisioning-profile and --team sign a device build only"; return false; }
        return true;
    }
    if (!any) return true;
    if (s.identity.empty() || s.profile.empty()) { error = "a signed device build takes both --identity <name> and --provisioning-profile <file> (--team is optional); without both it is signed ad hoc"; return false; }
    // the profile first: what it says needs no other tool than security's decoder
    const std::vector<std::string> dargs{"cms", "-D", "-i", safe_path(s.profile)};
    ToolRun r;
    if (!platform::exists(s.profile)) { error = "--provisioning-profile " + s.profile + " does not exist"; return false; }
    if (!run_tool("/usr/bin/security", dargs, 60, "the file is a provisioning profile (.mobileprovision) as Xcode or the developer portal gives it", r, error)) return false;
    if (r.exit_code != 0) { error = "security cms -D -i " + s.profile + " does not decode the provisioning profile: " + last_line(r.output); return false; }
    // security prints the plist on stdout and may warn on stderr; the plist starts at its declaration
    const std::size_t start = r.output.find("<?xml");
    if (!read_profile(start == std::string::npos ? std::string_view(r.output) : std::string_view(r.output).substr(start), profile, error)) { error = s.profile + ": " + error; return false; }
    char now[21];
    platform::format_utc(platform::wall_ns(), now);
    if (!check_profile(profile, bundle, s.team, now, error)) return false;
    std::vector<codesign::Report> listed;
    if (!codesign::identities(codesign::Kind::AppleBundle, listed, error)) return false;
    // the identity resolves to one certificate, which the profile must name
    return pick_identity(listed, s.identity, identity, error) && check_profile_identity(profile, identity.hash, identity.name, error) &&
           check_profile_entitlements(profile, identity.name, release, error);
}

bool sign_bundle(std::string_view app, std::span<const std::string> nested, std::string_view identity, std::string_view entitlements, bool development, std::string& error) {
    codesign::Request q;
    q.path = std::string(app);
    q.kind = codesign::Kind::AppleBundle;
    q.identity = std::string(identity);
    // a development or ad hoc signature: no hardened runtime, no timestamp server
    q.apple.hardened = q.apple.timestamp = false;
    q.apple.development = development;
    q.apple.entitlements = std::string(entitlements);
    q.apple.nested.assign(nested.begin(), nested.end());
    codesign::Report report;
    return codesign::sign(q, report, error);
}

}  // namespace jage::build::ios::detail
