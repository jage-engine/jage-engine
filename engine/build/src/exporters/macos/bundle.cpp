// The macOS exporter's application bundle: Info.plist, the Mach-O minimum, the bundle's layout and its signature (manual 28, "The macOS application").
#include <algorithm>
#include <charconv>

#include "../../json_members.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/macos_seal.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build {
namespace {

// the Info.plist key of each use of player.usage
struct Usage { std::string_view name, key; };
constexpr Usage kUsage[] = {{"camera", "NSCameraUsageDescription"}, {"local_network", "NSLocalNetworkUsageDescription"}, {"microphone", "NSMicrophoneUsageDescription"}};
constexpr std::string_view kMinimumSystem = "15.0";  // the engine's Metal floor (manual 08), for a player that names none

std::string xml(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out.push_back(c);
    }
    return out;
}

std::string unxml(std::string text) {
    static constexpr std::pair<std::string_view, char> kEntities[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}};
    for (const auto& [from, to] : kEntities)
        for (std::size_t at = 0; (at = text.find(from, at)) != std::string::npos; ++at) text.replace(at, from.size(), 1, to);
    return text;
}

// The string that follows a key in a plist this file wrote; [begin, end) is its text.
bool plist_value(const std::string& plist, std::string_view key, std::size_t& begin, std::size_t& end) {
    const std::string open = "<key>" + std::string(key) + "</key>\n\t<string>";
    const std::size_t at = plist.find(open);
    if (at == std::string::npos) return false;
    begin = at + open.size();
    end = plist.find("</string>", begin);
    return end != std::string::npos;
}

std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) noexcept {
    return at + 4 <= b.size() ? static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24 : 0;
}
std::uint32_t be32(std::span<const std::uint8_t> b, std::size_t at) noexcept {
    return at + 4 <= b.size() ? static_cast<std::uint32_t>(b[at]) << 24 | static_cast<std::uint32_t>(b[at + 1]) << 16 | static_cast<std::uint32_t>(b[at + 2]) << 8 | static_cast<std::uint32_t>(b[at + 3]) : 0;
}
constexpr std::uint32_t kMacho64 = 0xfeedfacf, kMacho32 = 0xfeedface, kMachoFat = 0xcafebabe;

// `a` before `b`, each "<major>[.<minor>[.<patch>]]"; a part that is no number counts as 0.
bool system_older(std::string_view a, std::string_view b) noexcept {
    for (int part = 0; part < 3; ++part) {
        const auto next = [](std::string_view& v) noexcept {
            const std::size_t dot = v.find('.');
            unsigned n = 0;
            (void)std::from_chars(v.data(), v.data() + std::min(dot, v.size()), n);
            v = dot == std::string_view::npos ? std::string_view() : v.substr(dot + 1);
            return n;
        };
        if (const unsigned x = next(a), y = next(b); x != y) return x < y;
    }
    return false;
}

}  // namespace

std::string info_plist(const AppSettings& s, std::string_view executable, std::uint64_t sequence, std::string_view build_id, std::string_view minimum_system, bool screensaver) {
    std::vector<std::pair<std::string, std::string>> entries;
    const auto text = [&](std::string_view key, std::string_view value) { entries.emplace_back(std::string(key), "<string>" + xml(value) + "</string>"); };
    text("CFBundleDevelopmentRegion", "en");
    text("CFBundleDisplayName", s.name);
    text("CFBundleExecutable", executable);
    text("CFBundleIconFile", "AppIcon");
    text("CFBundleIdentifier", screensaver ? s.identifier + ".saver" : s.identifier);
    text("CFBundleInfoDictionaryVersion", "6.0");
    text("CFBundleName", s.name);
    text("CFBundlePackageType", screensaver ? "BNDL" : "APPL");
    text("CFBundleShortVersionString", s.version);
    text("CFBundleVersion", std::to_string(sequence));
    text("JAGEEngine", core::kProductName);
    text("JAGEEngineVersion", core::version_string());
    if (!screensaver) text("LSApplicationCategoryType", s.category);
    text("LSMinimumSystemVersion", minimum_system.empty() ? kMinimumSystem : minimum_system);
    entries.emplace_back("NSHighResolutionCapable", "<true/>");
    if (!s.copyright.empty()) text("NSHumanReadableCopyright", s.copyright);
    text("NSPrincipalClass", screensaver ? kSaverClass : "NSApplication");
    text("JageBuildId", build_id.substr(0, 12));
    for (const auto& [what, reason] : s.usage)
        for (const Usage& u : kUsage) if (u.name == what) text(u.key, reason);
    std::sort(entries.begin(), entries.end());
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n";
    for (const auto& [key, value] : entries) out += "\t<key>" + key + "</key>\n\t" + value + "\n";
    return out + "</dict>\n</plist>\n";
}

bool is_macho(std::span<const std::uint8_t> bytes) noexcept {
    const std::uint32_t magic = le32(bytes, 0);
    return magic == kMacho64 || magic == kMacho32 || be32(bytes, 0) == kMachoFat;
}

std::string bundle_minimum_system(std::span<const std::uint8_t> bytes) {
    std::string m = macho_minimum_system(bytes);
    return m.empty() ? std::string(kMinimumSystem) : m;
}

std::string macho_minimum_system(std::span<const std::uint8_t> b) {
    if (be32(b, 0) == kMachoFat) {
        // a universal file: its first slice speaks for it
        const std::uint32_t offset = be32(b, 16), size = be32(b, 20);
        if (be32(b, 4) == 0 || offset > b.size() || size > b.size() - offset) return {};
        b = b.subspan(offset, size);
    }
    const std::uint32_t magic = le32(b, 0);
    if (magic != kMacho64 && magic != kMacho32) return {};
    const std::uint32_t count = le32(b, 16);
    std::size_t at = magic == kMacho64 ? 32 : 28;
    for (std::uint32_t i = 0; i < count && at + 8 <= b.size(); ++i) {
        const std::uint32_t command = le32(b, at), size = le32(b, at + 4);
        if (size < 8 || size > b.size() - at) return {};
        std::uint32_t version = 0;
        if (command == 0x32 && size >= 16 && le32(b, at + 8) == 1) version = le32(b, at + 12);  // LC_BUILD_VERSION of the platform macOS
        if (command == 0x24 && size >= 12) version = le32(b, at + 8);                             // LC_VERSION_MIN_MACOSX
        if (version != 0) return std::to_string(version >> 16) + "." + std::to_string((version >> 8) & 0xff) + ((version & 0xff) != 0 ? "." + std::to_string(version & 0xff) : std::string());
        at += size;
    }
    return {};
}

std::string bundle_of_layout(std::string_view layout) {
    const std::string dir = platform::normalize(layout);
    constexpr std::string_view resources = "/Contents/Resources";
    if (!dir.ends_with(resources)) return {};
    const std::string bundle = dir.substr(0, dir.size() - resources.size());
    return bundle.ends_with(".app") || bundle.ends_with(".saver") ? bundle : std::string();
}

bool bundle_executable(std::string_view app, std::string& name, std::string& error) {
    std::string plist;
    std::size_t begin = 0, end = 0;
    if (!platform::read_text(platform::join(app, "Contents/Info.plist"), plist) || !plist_value(plist, "CFBundleExecutable", begin, end)) { error = std::string(app) + " has no Info.plist that names its executable"; return false; }
    name = unxml(plist.substr(begin, end - begin));
    return true;
}

bool sign_app_bundle(std::string_view app, std::string_view identity, std::string& skipped, std::string& error) {
    skipped.clear();
    const std::string bundle(app), who(identity);
    if (host_platform() != "macos") { skipped = "codesign runs on macOS only, and a signature the bundle carried no longer covers its files; on a Mac, codesign --force --sign - \"" + bundle + "\" signs it"; return true; }
    std::string name;
    if (!bundle_executable(bundle, name, error)) return false;
    const std::string executable = platform::join(platform::join(bundle, "Contents/MacOS"), name);
    {
        platform::MappedFile program;
        if (!program.open(executable) || !is_macho(program.bytes())) { skipped = "its executable is no Mach-O program"; return true; }
    }
    codesign::Request request;
    request.path = bundle;
    request.kind = codesign::Kind::AppleBundle;
    request.identity = who;
    // an ad hoc bundle keeps the signature it always had: no hardened runtime, which would refuse a development build's JIT
    request.apple.hardened = request.apple.timestamp = who != codesign::kAdHoc;
    codesign::Report report;
    if (!codesign::sign(request, report, error)) return false;
    skipped = report.skipped;
    return true;
}

bool finish_app_bundle(std::string_view app, std::string_view build_id, bool seal_follows, std::vector<std::string>& warnings, std::string& error) {
    const std::string file = platform::join(app, "Contents/Info.plist");
    std::string plist;
    std::size_t begin = 0, end = 0;
    if (!platform::read_text(file, plist) || !plist_value(plist, "JageBuildId", begin, end)) { error = file + " names no JageBuildId"; return false; }
    std::string next = plist.substr(0, begin) + std::string(build_id.substr(0, 12)) + plist.substr(end);
    const auto set = [&next](std::string_view key, std::string_view value) {
        std::size_t from = 0, to = 0;
        if (!value.empty() && plist_value(next, key, from, to)) next = next.substr(0, from) + xml(value) + next.substr(to);
    };
    // the engine and the oldest macOS of the player the bundle holds now
    std::string text, name;
    core::json::Value manifest;
    core::json::ParseError parse_error;
    if (platform::read_text(platform::join(app, "Contents/Resources/manifest.json"), text) && core::json::parse(text, manifest, parse_error))
        if (const core::json::Value* identity = manifest.find("identity"); identity != nullptr) set("JAGEEngineVersion", detail::string_or_empty(*identity, "engine"));
    if (std::string unnamed; bundle_executable(app, name, unnamed)) {
        platform::MappedFile program;
        std::size_t from = 0, to = 0;
        // never older than before: the shader pack's libraries stay the build's own
        if (program.open(platform::join(platform::join(app, "Contents/MacOS"), name)) && plist_value(next, "LSMinimumSystemVersion", from, to))
            if (const std::string now = macho_minimum_system(program.bytes()); system_older(unxml(next.substr(from, to - from)), now)) set("LSMinimumSystemVersion", now);
    }
    if (next != plist && !platform::write_text(file, next)) { error = "cannot write " + file; return false; }
    // a bundle sealed with an identity is sealed again the same way: JAGE_APPLE_SIGN_IDENTITY, else the dry run for jage seal on the signing Mac
    if (host_platform() == "macos" && macos::sealed_with_identity(app)) {
        if (seal_follows) return true;
        macos::SealOptions options;
        std::string profile;
        const bool notarize = platform::get_env(codesign::notary_profile_variable(), profile) && !profile.empty();
        if (!macos::read_seal_options("", false, "", "", options, error)) return false;
        if (options.identity == codesign::kAdHoc) options.identity = std::string(codesign::kDryRun);
        options.notarize = notarize && options.identity != codesign::kDryRun;
        options.notary_profile = profile;
        macos::SealReport report;
        if (!macos::seal_finished_bundle(app, options, report, error)) return false;
        warnings.insert(warnings.end(), report.warnings.begin(), report.warnings.end());
        if (options.identity == codesign::kDryRun)
            warnings.push_back("the bundle " + std::string(platform::file_name(app)) + " is sealed as a dry run: jage seal with the Developer ID on the signing Mac makes it notarised (manual 28, \"The macOS application\")");
        return true;
    }
    std::string skipped;
    if (!sign_app_bundle(app, "-", skipped, error)) return false;
    if (!skipped.empty()) warnings.push_back("the bundle " + std::string(platform::file_name(app)) + " is not code signed: " + skipped);
    return true;
}

}  // namespace jage::build
