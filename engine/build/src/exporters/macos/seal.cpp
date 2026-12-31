// The macOS bundle's seal: nested code first, then the bundle, each hardened and timestamped, notarised and stapled (manual 28, "The macOS application").
#include "jage/build/macos_seal.hpp"

#include <algorithm>
#include <chrono>
#include <map>

#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/scripting.hpp"

#if defined(__APPLE__)
#include <sys/xattr.h>
#endif

namespace jage::build::macos {
namespace {

using core::json::Type;
using core::json::Value;

constexpr std::string_view kJit = "com.apple.security.cs.allow-jit", kUnsignedMemory = "com.apple.security.cs.allow-unsigned-executable-memory",
                           kDyldVariables = "com.apple.security.cs.allow-dyld-environment-variables", kLibraryValidation = "com.apple.security.cs.disable-library-validation";
// Apple's Hardened Runtime keys and the resource keys a game may need; get-task-allow and the app sandbox are not among them
constexpr std::string_view kKnown[] = {kJit, kUnsignedMemory, kDyldVariables, kLibraryValidation, "com.apple.security.cs.disable-executable-page-protection",
                                       "com.apple.security.cs.debugger", "com.apple.security.device.audio-input", "com.apple.security.device.camera",
                                       "com.apple.security.personal-information.location", "com.apple.security.personal-information.addressbook",
                                       "com.apple.security.personal-information.calendars", "com.apple.security.personal-information.photos-library",
                                       "com.apple.security.automation.apple-events"};
constexpr std::pair<std::string_view, std::string_view> kUsageKeys[] = {{"camera", "com.apple.security.device.camera"}, {"microphone", "com.apple.security.device.audio-input"}};
constexpr std::string_view kBuildHint = "jage build --platform macos --sign-identity dry-run";

double since(std::chrono::steady_clock::time_point at) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - at).count(); }

std::string env_or(std::string_view given, std::string_view variable) {
    std::string value(given);
    if (value.empty()) (void)platform::get_env(variable, value);
    return value;
}

constexpr std::string_view kSpace = " \t\r\n";

// <true/> or <false/> at the start of `rest`, a space before the slash allowed.
bool boolean_element(std::string_view rest, bool& value) {
    std::string_view name;
    if (rest.starts_with("<true")) name = "<true";
    else if (rest.starts_with("<false")) name = "<false";
    else return false;
    const std::size_t close = rest.find_first_not_of(kSpace, name.size());
    if (close == std::string_view::npos || rest.substr(close, 2) != "/>") return false;
    value = name == "<true";
    return true;
}

// The boolean entries of a property list; false when a key holds another value.
bool plist_entries(std::string_view text, std::vector<std::pair<std::string, bool>>& out) {
    out.clear();
    for (std::size_t at = text.find("<key>"); at != std::string_view::npos; at = text.find("<key>", at + 5)) {
        const std::size_t end = text.find("</key>", at);
        if (end == std::string_view::npos) return false;
        const std::size_t v = text.find_first_not_of(kSpace, end + 6);
        bool on = false;
        if (v == std::string_view::npos || !boolean_element(text.substr(v), on)) return false;
        out.emplace_back(std::string(text.substr(at + 5, end - at - 5)), on);
    }
    return true;
}

// The body of a property list's top dict: empty for <dict/>; false when the text is no plist holding a dict.
bool plist_dict(std::string_view text, std::string_view& body) {
    const std::size_t plist = text.find("<plist");
    if (plist == std::string_view::npos) return false;
    const std::size_t open = text.find("<dict", plist);
    if (open == std::string_view::npos) return false;
    const std::size_t tag_end = text.find('>', open);
    if (tag_end == std::string_view::npos) return false;
    const std::string_view tag = text.substr(open, tag_end - open + 1);
    if (tag.find_first_not_of(kSpace, 5) != std::string_view::npos && tag.substr(tag.find_first_not_of(kSpace, 5)) == "/>") {
        body = {};
        return true;
    }
    if (tag != "<dict>") return false;
    const std::size_t close = text.rfind("</dict>");
    if (close == std::string_view::npos || close < tag_end || text.find("</plist>", close) == std::string_view::npos) return false;
    body = text.substr(tag_end + 1, close - tag_end - 1);
    return true;
}

// The manifest's rebased code libraries and whether the start rebuilds any library from a code base's diff.
void rebuilt_code_of(const std::string& layout, std::vector<std::string>& files, bool& rebuilt) {
    files.clear();
    rebuilt = false;
    std::string text;
    Value m;
    core::json::ParseError perr;
    if (!platform::read_text(platform::join(layout, "manifest.json"), text) || !core::json::parse(text, m, perr)) return;
    const Value* player = m.find("player");
    if (player == nullptr || player->type() != Type::Object) return;
    const Value* g = player->find("game");
    const Value* gp = player->find("game_patch");
    if (g != nullptr && g->type() == Type::String && !g->as_string().empty() && gp != nullptr && gp->type() == Type::String && !gp->as_string().empty()) {
        files.push_back(g->as_string());
        rebuilt = true;
    }
    if (const Value* mp = player->find("module_patches"); mp != nullptr && mp->type() == Type::Array)
        for (const Value& entry : mp->as_array()) {
            if (entry.type() != Type::Object) continue;
            const Value* mod = entry.find("module");
            const Value* pat = entry.find("patch");
            if (mod != nullptr && mod->type() == Type::String && !mod->as_string().empty() && pat != nullptr && pat->type() == Type::String && !pat->as_string().empty()) {
                files.push_back(mod->as_string());
                rebuilt = true;
            }
        }
}

bool is_macho_file(const std::string& path) {
    platform::MappedFile f;
    return f.open(path) && is_macho(f.bytes());
}

}  // namespace

bool read_seal_options(std::string_view identity, bool notarize, std::string_view profile, std::string_view entitlements, SealOptions& out, std::string& error, std::string_view notary_keychain) {
    out = SealOptions{};
    out.identity = env_or(identity, codesign::identity_variable(codesign::Kind::AppleBundle));
    if (out.identity.empty()) out.identity = std::string(codesign::kAdHoc);
    out.notarize = notarize;
    out.notary_profile = env_or(profile, codesign::notary_profile_variable());
    out.notary_keychain = env_or(notary_keychain, codesign::notary_keychain_variable());
    out.entitlements = std::string(entitlements);
    const bool adhoc = out.identity == codesign::kAdHoc, dry = out.identity == codesign::kDryRun;
    if (notarize && adhoc) {
        error = "--notarize needs --sign-identity <Developer ID Application name|SHA-1> or JAGE_APPLE_SIGN_IDENTITY: Apple notarises a Developer ID signature, never an ad hoc one";
        return false;
    }
    if ((!adhoc || notarize || !out.entitlements.empty() || !notary_keychain.empty()) && host_platform() != "macos") {
        error = "--sign-identity, --notarize, --notary-keychain and --entitlements seal a macOS bundle with Apple's codesign and notarytool, which run on macOS only: seal it on a Mac";
        return false;
    }
    if (!notary_keychain.empty() && !notarize) { error = "--notary-keychain goes with --notarize and --sign-identity: without --notarize nothing is notarised"; return false; }
    if (!out.entitlements.empty() && adhoc) { error = "--entitlements go with --sign-identity: an ad hoc bundle carries none"; return false; }
    if (!out.entitlements.empty() && !platform::exists(out.entitlements)) { error = "no entitlements file at " + out.entitlements; return false; }
    if (notarize && !out.notary_keychain.empty()) {
        if (out.notary_keychain.find_first_of("\r\n") != std::string::npos) { error = "a notary keychain path with a line break is refused"; return false; }
        out.notary_keychain = platform::absolute_path(out.notary_keychain);
        if (!platform::exists(out.notary_keychain)) { error = "no notary keychain file at " + out.notary_keychain; return false; }
    }
    if (notarize && dry) out.notary_profile = std::string(codesign::kDryRun);
    if (notarize && out.notary_profile.empty()) {
        error = "--notarize needs --notary-profile <keychain item> or JAGE_NOTARY_KEYCHAIN_PROFILE: the name xcrun notarytool store-credentials gave the credential (manual 28, \"The macOS application\")";
        return false;
    }
    return true;
}

bool read_project_entitlements(const Value& settings, std::vector<std::pair<std::string, bool>>& out, std::string& error) {
    out.clear();
    const Value* player = settings.find("player");
    const Value* mac = player != nullptr && player->type() == Type::Object ? player->find("macos") : nullptr;
    const Value* map = mac != nullptr && mac->type() == Type::Object ? mac->find("entitlements") : nullptr;
    if (map == nullptr || map->is_null()) return true;
    if (map->type() != Type::Object) { error = "player.macos.entitlements is not a map of entitlement keys to true or false"; return false; }
    for (const auto& [key, value] : map->as_object()) {
        if (key.find("get-task-allow") != std::string::npos) { error = "player.macos.entitlements names " + key + ", which lets any debugger attach and which Developer ID and notarisation refuse"; return false; }
        if (std::find(std::begin(kKnown), std::end(kKnown), key) == std::end(kKnown)) {
            error = "player.macos.entitlements names " + key + ", no Hardened Runtime or resource entitlement a game bundle takes (manual 28, \"The macOS application\")";
            return false;
        }
        if (value.type() != Type::Bool) { error = "player.macos.entitlements." + key + " is not true or false"; return false; }
        out.emplace_back(key, value.as_bool());
    }
    std::sort(out.begin(), out.end());
    return true;
}

bool read_entitlement_inputs(const Value& settings, EntitlementInputs& out, std::string& error) {
    out.native_libraries.clear();
    const Value* player = settings.find("player");
    const Value* libs = player != nullptr && player->type() == Type::Object ? player->find("native_libraries") : nullptr;
    const Value* mac = libs != nullptr && libs->type() == Type::Object ? libs->find("osx-arm64") : nullptr;
    if (mac != nullptr && mac->type() == Type::Array)
        for (const Value& f : mac->as_array()) if (f.type() == Type::String) out.native_libraries.push_back(f.as_string());
    return read_project_entitlements(settings, out.project, error);
}

bool uses_steam(std::span<const std::string> native_libraries) {
    return std::any_of(native_libraries.begin(), native_libraries.end(), [](const std::string& f) { return scripting::native_import_stem(platform::file_name(f)) == "steam_api"; });
}

std::vector<std::pair<std::string, bool>> computed_entitlements(const EntitlementInputs& in) {
    std::map<std::string, bool> keys;
    if (in.coreclr)
        for (const std::string_view k : {kJit, kUnsignedMemory, kDyldVariables, kLibraryValidation}) keys[std::string(k)] = true;
    for (const std::string& use : in.usage)
        for (const auto& [name, key] : kUsageKeys) if (name == use) keys[std::string(key)] = true;
    // Steamworks: its library and the overlay load into the game, the overlay through a dyld variable
    if (uses_steam(in.native_libraries)) keys[std::string(kLibraryValidation)] = keys[std::string(kDyldVariables)] = true;
    if (in.rebuilt_game) keys[std::string(kLibraryValidation)] = true;
    for (const auto& [key, on] : in.project) keys[key] = on;
    return {keys.begin(), keys.end()};
}

std::string entitlements_plist(std::span<const std::pair<std::string, bool>> keys) {
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n";
    for (const auto& [key, on] : keys) out += "\t<key>" + key + "</key>\n\t" + (on ? "<true/>" : "<false/>") + "\n";
    return out + "</dict>\n</plist>\n";
}

bool marked_code(std::string_view app, std::vector<std::string>& nested, std::string& error) {
    nested.clear();
    const std::string bundle = platform::normalize(app), layout = platform::join(bundle, "Contents/Resources");
    std::string text, executable;
    Value manifest;
    core::json::ParseError perr;
    if (!platform::read_text(platform::join(layout, "manifest.json"), text) || !core::json::parse(text, manifest, perr) || manifest.find("files") == nullptr || manifest.find("files")->type() != Type::Array) {
        error = bundle + " holds no build manifest in Contents/Resources: seal a bundle jage build made";
        return false;
    }
    if (!bundle_executable(bundle, executable, error)) return false;
    const std::string main = "Contents/MacOS/" + executable;
    bool main_marked = false;
    for (const Value& f : manifest.find("files")->as_array()) {
        const Value* p = f.find("path");
        if (p == nullptr || p->type() != Type::String) continue;
        const std::string full = platform::normalize(platform::join(layout, p->as_string()));
        if (!full.starts_with(bundle + "/")) continue;
        const std::string rel = full.substr(bundle.size() + 1);
        const Value* s = f.find("signed");
        const bool marked = s != nullptr && s->type() == Type::Bool && s->as_bool();
        if (!is_macho_file(full)) continue;
        if (!marked) {
            error = "the manifest of " + bundle + " lists " + p->as_string() + " without the signed mark, so a signature that rewrites it fails the start's check: build the bundle with " + std::string(kBuildHint) +
                    " (manual 28, \"The macOS application\"), then seal it";
            return false;
        }
        if (rel == main) main_marked = true;
        else nested.push_back(rel);
    }
    if (!main_marked) { error = "the manifest of " + bundle + " does not list its executable " + main + " as signed: build the bundle with " + std::string(kBuildHint); return false; }
    inside_out(nested);
    return true;
}

void inside_out(std::vector<std::string>& paths) {
    const auto depth = [](const std::string& p) { return std::count(p.begin(), p.end(), '/'); };
    std::sort(paths.begin(), paths.end(), [&](const std::string& a, const std::string& b) { return depth(a) != depth(b) ? depth(a) > depth(b) : a < b; });
}

bool sealed_with_identity(std::string_view app) {
    std::vector<std::string> nested;
    std::string ignored;
    return marked_code(app, nested, ignored) && !nested.empty();
}

std::string info_plist_entitlements(std::span<const std::pair<std::string, bool>> keys) {
    std::string out = "\t<key>JageEntitlements</key>\n\t<dict>\n";
    for (const auto& [key, on] : keys) out += "\t\t<key>" + key + "</key>\n\t\t" + (on ? "<true/>" : "<false/>") + "\n";
    return out + "\t</dict>\n";
}

bool bundle_entitlements(std::string_view app, std::vector<std::pair<std::string, bool>>& keys, std::string& error) {
    keys.clear();
    std::string plist;
    if (!platform::read_text(platform::join(app, "Contents/Info.plist"), plist)) { error = std::string(app) + " has no Info.plist"; return false; }
    const std::size_t at = plist.find("<key>JageEntitlements</key>");
    if (at == std::string::npos) return true;
    const std::size_t open = plist.find("<dict>", at), close = plist.find("</dict>", at);
    if (open == std::string::npos || close == std::string::npos || close < open || !plist_entries(std::string_view(plist).substr(open + 6, close - open - 6), keys)) {
        error = "the JageEntitlements of " + std::string(app) + "/Contents/Info.plist is no map of keys to true or false";
        return false;
    }
    return true;
}

bool finished_entitlements(std::string_view app, std::vector<std::pair<std::string, bool>>& keys, std::string& error) {
    // the entitlements the build computed, which its Info.plist names
    if (!bundle_entitlements(app, keys, error)) return false;
    std::vector<std::string> rebuilt_files;
    bool rebuilt = false;
    rebuilt_code_of(platform::join(app, "Contents/Resources"), rebuilt_files, rebuilt);
    // as computed_entitlements: the project's own setting of the key wins
    if (rebuilt && std::none_of(keys.begin(), keys.end(), [](const auto& k) { return k.first == kLibraryValidation; })) {
        keys.emplace_back(std::string(kLibraryValidation), true);
        std::sort(keys.begin(), keys.end());
    }
    return true;
}

bool read_entitlements_file(std::string_view file, std::vector<std::pair<std::string, bool>>& keys, std::string& error) {
    std::string text;
    if (!platform::read_text(file, text)) { error = "cannot read " + std::string(file); return false; }
    std::string_view body;
    if (!plist_dict(text, body)) { error = std::string(file) + " is no property list holding a dict of entitlements"; return false; }
    if (!plist_entries(body, keys)) { error = std::string(file) + " holds an entitlement that is not true or false, which a game bundle does not take"; return false; }
    std::sort(keys.begin(), keys.end());
    if (const auto twice = std::adjacent_find(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.first == b.first; }); twice != keys.end()) {
        error = std::string(file) + " names " + twice->first + " twice";
        return false;
    }
    for (const auto& [key, on] : keys)
        if (on && key.find("get-task-allow") != std::string::npos) {
            error = std::string(file) + " grants get-task-allow, which lets any debugger attach and which Developer ID and notarisation refuse";
            return false;
        }
    return true;
}

bool seal_bundle(std::string_view app, std::span<const std::string> nested, std::span<const std::pair<std::string, bool>> keys, const SealOptions& options, SealReport& report, std::string& error) {
    report = SealReport{};
    const bool adhoc = options.identity == codesign::kAdHoc, dry = options.identity == codesign::kDryRun;
    report.app_signing = adhoc ? "adhoc" : dry ? "dry-run" : "developer-id";
    report.nested.assign(nested.begin(), nested.end());
    std::vector<std::pair<std::string, bool>> carried(keys.begin(), keys.end());
    if (!options.entitlements.empty() && !read_entitlements_file(options.entitlements, carried, error)) return false;
    // an ad hoc signature has no team, and library validation compares teams: the dry run turns it off where a Developer ID signature passes it
    if (dry) {
        std::erase_if(carried, [](const auto& k) { return k.first == kLibraryValidation; });
        carried.emplace_back(std::string(kLibraryValidation), true);
        std::sort(carried.begin(), carried.end());
    }
    for (const auto& [key, on] : carried) if (on) report.entitlements.push_back(key);
    std::string file;
    if (!carried.empty()) {
        file = platform::temp_sibling(platform::join(platform::process_temp_directory(), "jage-seal-entitlements")) + ".plist";
        if (!platform::write_text(file, entitlements_plist(carried))) { error = "cannot write " + file; return false; }
    }
    struct Remove {
        const std::string& f;
        ~Remove() { if (!f.empty()) (void)platform::remove_file(f); }
    } const remove{file};
    codesign::Request q;
    q.path = std::string(app);
    q.kind = codesign::Kind::AppleBundle;
    q.identity = options.identity;
    q.apple.hardened = q.apple.timestamp = !adhoc;
    q.apple.entitlements = file;
    q.apple.nested = report.nested;
    // every refusal before anything is signed: the entitlements, the nested code, the identity
    if (!codesign::check(q, error)) return false;
    if (!adhoc && !dry) {
        std::vector<codesign::Report> all;
        codesign::Report found;
        if (!codesign::identities(codesign::Kind::AppleBundle, all, error) || !codesign::choose_identity(codesign::Kind::AppleBundle, all, options.identity, found, error)) return false;
        if (!found.signer.starts_with("Developer ID Application:")) {
            error = "\"" + found.signer + "\" is no Developer ID Application identity: a macOS bundle a Mac starts from a download carries a Developer ID signature, and only that is notarised";
            return false;
        }
        q.identity = found.digest;
    }
    const auto signing = std::chrono::steady_clock::now();
    codesign::Report signed_report;
    if (!codesign::sign(q, signed_report, error)) return false;
    report.stages.push_back({"sign", since(signing)});
    report.signer = signed_report.signer;
    report.team = signed_report.team;
    if (options.notarize) {
        codesign::Report n;
        if (!codesign::notarize(app, options.notary_profile, n, error, options.notary_keychain)) return false;
        if (n.mode != codesign::Mode::DryRun) {
            report.stages.push_back({"notarize", n.notarize_seconds});
            report.stages.push_back({"staple", n.staple_seconds});
        }
    }
    codesign::Report checked;
    if (!codesign::verify(app, codesign::Kind::AppleBundle, checked, error)) return false;
    report.notarized = checked.notarized;
    report.stapled = checked.stapled;
    if (!adhoc && !dry && options.notarize) {
        std::string why;
        if (codesign::gatekeeper_accepts(app, why) != codesign::Verdict::Pass) { error = std::string(app) + ": " + why; return false; }
        report.gatekeeper = true;
    }
    return true;
}

bool quarantined(std::string_view app) {
#if defined(__APPLE__)
    const auto has = [](const std::string& path) { return ::getxattr(path.c_str(), "com.apple.quarantine", nullptr, 0, 0, XATTR_NOFOLLOW) >= 0; };
    std::string exe, ignored;
    return has(std::string(app)) || (bundle_executable(app, exe, ignored) && has(platform::join(app, "Contents/MacOS/" + exe)));
#else
    (void)app;
    return false;
#endif
}

bool seal_finished_bundle(std::string_view app, const SealOptions& options, SealReport& report, std::string& error) {
    report = SealReport{};
    if (options.identity == codesign::kAdHoc) {
        error = "jage seal signs with an identity: --sign-identity <Developer ID Application name|SHA-1> or dry-run (or JAGE_APPLE_SIGN_IDENTITY)";
        return false;
    }
    std::string bundle = platform::normalize(app);
    if (!bundle.ends_with(".app") && !bundle.ends_with(".saver")) bundle = bundle_of_layout(layout_directory(bundle));
    if (bundle.empty() || !platform::exists(platform::join(bundle, "Contents/Info.plist"))) { error = std::string(app) + " is no macOS application bundle and holds none"; return false; }
    std::vector<std::string> nested;
    if (!marked_code(bundle, nested, error)) return false;
    // rebased code keeps the code base's signed bytes, which the start's diff applies to byte for byte
    std::vector<std::string> rebuilt_files;
    bool rebuilt = false;
    rebuilt_code_of(platform::join(bundle, "Contents/Resources"), rebuilt_files, rebuilt);
    for (const std::string& f : rebuilt_files) std::erase(nested, platform::normalize("Contents/Resources/" + f));
    std::vector<std::pair<std::string, bool>> keys;
    if (!finished_entitlements(bundle, keys, error)) return false;
    if (!seal_bundle(bundle, nested, keys, options, report, error)) return false;
    report.quarantined = quarantined(bundle);
    if (report.quarantined && !report.notarized)
        report.warnings.push_back(bundle + " carries the quarantine attribute and no notarisation: macOS holds its start at _dyld_start (\"ASP: Security policy would not allow process\") with no message; seal it with a Developer ID and --notarize, or start a copy without the attribute (xattr -dr com.apple.quarantine <bundle>)");
    return true;
}

core::json::Object seal_json(const SealReport& r) {
    core::json::Array nested, keys, stages, warnings;
    for (const std::string& w : r.warnings) warnings.emplace_back(w);
    for (const std::string& n : r.nested) nested.emplace_back(n);
    for (const std::string& k : r.entitlements) keys.emplace_back(k);
    for (const SealStage& s : r.stages) stages.emplace_back(core::json::Object{{"name", Value(s.name)}, {"seconds", Value(s.seconds)}});
    return {{"app_signing", Value(r.app_signing)}, {"signer", Value(r.signer)}, {"team", Value(r.team)}, {"notarized", Value(r.notarized)}, {"stapled", Value(r.stapled)},
            {"gatekeeper", Value(r.gatekeeper)}, {"nested", Value(std::move(nested))}, {"entitlements", Value(std::move(keys))}, {"stages", Value(std::move(stages))},
            {"quarantined", Value(r.quarantined)}, {"warnings", Value(std::move(warnings))}};
}

}  // namespace jage::build::macos
