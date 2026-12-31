// The iOS bundle's property lists: Info.plist, the bundle identifier, the orientations, the icons and Apple's XML form (manual 28, "iOS").
#include <algorithm>
#include <cstdlib>

#include "ios_internal.hpp"
#include "jage/build/codesign.hpp"
#include "jage/build/ios.hpp"
#include "jage/core/sha1.hpp"
#include "jage/core/version.hpp"

namespace jage::build::ios {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kOrientations[] = {"portrait", "portrait-upside-down", "landscape-left", "landscape-right"};
constexpr std::string_view kOrientationKeys[] = {"UIInterfaceOrientationPortrait", "UIInterfaceOrientationPortraitUpsideDown", "UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"};
// the first system that ignores UIRequiresFullScreen: one after the newest the full screen was measured on (manual 28, "The bundle")
constexpr std::string_view kFullScreenIgnoredFrom = "28";
// iPhone 60 pt at 2x and 3x, iPad 76 pt at 2x and the iPad Pro's 83.5 pt at 2x
constexpr IconFile kIcons[] = {{"AppIcon60x60@2x.png", 120}, {"AppIcon60x60@3x.png", 180}, {"AppIcon76x76@2x.png", 152}, {"AppIcon83.5x83.5@2x.png", 167}};

struct Usage { std::string_view name, key; };
constexpr Usage kUsage[] = {{"camera", "NSCameraUsageDescription"}, {"local_network", "NSLocalNetworkUsageDescription"}, {"microphone", "NSMicrophoneUsageDescription"}, {"photo_library", "NSPhotoLibraryAddUsageDescription"},
                            {"photo_album", "NSPhotoLibraryUsageDescription"}};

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

void write_value(const Value& v, int depth, std::string& out) {
    const std::string tabs(static_cast<std::size_t>(depth), '\t');
    switch (v.type()) {
        case Type::Bool: out += tabs + (v.as_bool() ? "<true/>\n" : "<false/>\n"); break;
        case Type::Int: out += tabs + "<integer>" + std::to_string(v.as_int()) + "</integer>\n"; break;
        case Type::Double: out += tabs + "<real>" + core::json::write_line(v).substr(0, core::json::write_line(v).size() - 1) + "</real>\n"; break;
        case Type::String: out += tabs + "<string>" + xml(v.as_string()) + "</string>\n"; break;
        case Type::Array:
            if (v.as_array().empty()) { out += tabs + "<array/>\n"; break; }
            out += tabs + "<array>\n";
            for (const Value& e : v.as_array()) write_value(e, depth + 1, out);
            out += tabs + "</array>\n";
            break;
        case Type::Object: {
            if (v.as_object().empty()) { out += tabs + "<dict/>\n"; break; }
            std::vector<const std::pair<std::string, Value>*> sorted;
            for (const auto& kv : v.as_object()) sorted.push_back(&kv);
            std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->first < b->first; });
            out += tabs + "<dict>\n";
            for (const auto* kv : sorted) {
                out += tabs + "\t<key>" + xml(kv->first) + "</key>\n";
                write_value(kv->second, depth + 1, out);
            }
            out += tabs + "</dict>\n";
            break;
        }
        case Type::Null: out += tabs + "<string></string>\n"; break;
    }
}

// A reader of the XML form: elements, text and the five entities; comments, the declaration and the doctype skipped.
class Reader {
public:
    explicit Reader(std::string_view text) : t_(text) {}

    bool document(Value& out, std::string& error) {
        skip();
        if (!open("plist")) return fail("no <plist> element", error);
        if (!value(out, error)) return false;
        skip();
        if (!close("plist")) return fail("<plist> holds more than one value", error);
        return true;
    }

private:
    bool fail(const std::string& what, std::string& error) {
        error = what + " at byte " + std::to_string(at_);
        return false;
    }
    void skip() {
        for (;;) {
            while (at_ < t_.size() && (t_[at_] == ' ' || t_[at_] == '\t' || t_[at_] == '\n' || t_[at_] == '\r')) ++at_;
            if (t_.substr(at_).starts_with("<?")) { const std::size_t e = t_.find("?>", at_); at_ = e == std::string_view::npos ? t_.size() : e + 2; continue; }
            if (t_.substr(at_).starts_with("<!--")) { const std::size_t e = t_.find("-->", at_); at_ = e == std::string_view::npos ? t_.size() : e + 3; continue; }
            if (t_.substr(at_).starts_with("<!")) { const std::size_t e = t_.find('>', at_); at_ = e == std::string_view::npos ? t_.size() : e + 1; continue; }
            return;
        }
    }
    // <name> or <name attributes>; `empty` is set for <name/>
    bool open(std::string_view name, bool* empty = nullptr) {
        skip();
        const std::string_view rest = t_.substr(at_);
        if (!rest.starts_with("<") || !rest.substr(1).starts_with(name)) return false;
        const char after = rest.size() > name.size() + 1 ? rest[name.size() + 1] : '\0';
        if (after != '>' && after != ' ' && after != '/') return false;
        const std::size_t e = t_.find('>', at_);
        if (e == std::string_view::npos) return false;
        if (empty != nullptr) *empty = t_[e - 1] == '/';
        at_ = e + 1;
        return true;
    }
    bool close(std::string_view name) {
        skip();
        const std::string tag = "</" + std::string(name) + ">";
        if (!t_.substr(at_).starts_with(tag)) return false;
        at_ += tag.size();
        return true;
    }
    std::string_view peek_name() {
        skip();
        if (at_ >= t_.size() || t_[at_] != '<') return {};
        std::size_t e = at_ + 1;
        while (e < t_.size() && t_[e] != '>' && t_[e] != ' ' && t_[e] != '/') ++e;
        return t_.substr(at_ + 1, e - at_ - 1);
    }
    bool text(std::string_view name, std::string& out, std::string& error) {
        bool empty = false;
        if (!open(name, &empty)) return fail("no <" + std::string(name) + ">", error);
        out.clear();
        if (empty) return true;
        const std::string tag = "</" + std::string(name) + ">";
        const std::size_t e = t_.find(tag, at_);
        if (e == std::string_view::npos) return fail("<" + std::string(name) + "> is not closed", error);
        std::string_view raw = t_.substr(at_, e - at_);
        at_ = e + tag.size();
        static constexpr std::pair<std::string_view, char> kEntities[] = {{"&lt;", '<'}, {"&gt;", '>'}, {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''}};
        for (std::size_t i = 0; i < raw.size();) {
            bool replaced = false;
            if (raw[i] == '&')
                for (const auto& [from, to] : kEntities)
                    if (raw.substr(i).starts_with(from)) { out.push_back(to); i += from.size(); replaced = true; break; }
            if (!replaced) out.push_back(raw[i++]);
        }
        return true;
    }
    bool value(Value& out, std::string& error) {
        if (++depth_ > 64) return fail("the property list nests deeper than 64", error);
        const std::string name(peek_name());
        bool ok = true;
        std::string s;
        if (name == "dict") {
            bool empty = false;
            (void)open("dict", &empty);
            Object o;
            while (!empty && peek_name() == "key") {
                std::string key;
                Value v;
                if (!text("key", key, error) || !value(v, error)) return false;
                o.emplace_back(std::move(key), std::move(v));
            }
            if (!empty && !close("dict")) return fail("a <dict> holds something other than <key> and its value", error);
            out = Value(std::move(o));
        } else if (name == "array") {
            bool empty = false;
            (void)open("array", &empty);
            Array a;
            while (!empty && !peek_name().empty() && peek_name() != "/array") {
                Value v;
                if (!value(v, error)) return false;
                a.push_back(std::move(v));
            }
            if (!empty && !close("array")) return fail("an <array> is not closed", error);
            out = Value(std::move(a));
        } else if (name == "true/" || name == "false/" || name == "true" || name == "false") {
            ok = open(name.starts_with("true") ? "true" : "false");
            out = Value(name.starts_with("true"));
        } else if (name == "string" || name == "date" || name == "data") {
            ok = text(name, s, error);
            if (name == "data") std::erase_if(s, [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; });
            out = Value(std::move(s));
        } else if (name == "integer") {
            ok = text(name, s, error);
            char* end = nullptr;
            const long long n = std::strtoll(s.c_str(), &end, 10);
            if (ok && (s.empty() || end != s.c_str() + s.size())) return fail("<integer> holds " + s, error);
            out = Value(static_cast<std::int64_t>(n));
        } else if (name == "real") {
            ok = text(name, s, error);
            out = Value(std::strtod(s.c_str(), nullptr));
        } else {
            return fail(name.empty() ? std::string("no value") : "an element <" + name + "> no property list has", error);
        }
        --depth_;
        return ok;
    }

    std::string_view t_;
    std::size_t at_ = 0;
    int depth_ = 0;
};

}  // namespace

std::string_view variant_sdk(Variant v) noexcept {
    switch (v) {
        case Variant::Device: return "iphoneos";
        case Variant::Simulator: return "iphonesimulator";
        case Variant::Catalyst: return "maccatalyst";
    }
    return "iphoneos";
}

std::uint32_t variant_platform(Variant v) noexcept {
    switch (v) {
        case Variant::Device: return 2;
        case Variant::Simulator: return 7;
        case Variant::Catalyst: return 6;
    }
    return 2;
}

std::string_view variant_preset(Variant v) noexcept {
    switch (v) {
        case Variant::Device: return "ios-arm64";
        case Variant::Simulator: return "ios-sim-arm64";
        case Variant::Catalyst: return "ios-catalyst-arm64";
    }
    return "ios-arm64";
}

std::string default_bundle_id(std::string_view project_name) {
    std::string slug;
    for (const char c : project_name) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') slug.push_back(c);
        else if (c >= 'A' && c <= 'Z') slug.push_back(static_cast<char>(c - 'A' + 'a'));
    }
    while (!slug.empty() && slug.front() == '-') slug.erase(slug.begin());
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    return "de.silentfuture." + (slug.empty() ? std::string("game") : slug);
}

bool valid_bundle_id(std::string_view id) noexcept {
    if (is_reserved_jage_bundle_id(id)) return false;
    std::size_t parts = 1, length = 0;
    for (const char c : id) {
        if (c == '.') { if (length == 0) return false; ++parts; length = 0; continue; }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
        // a part starts with a letter or a digit: an identifier is never read as a tool's option
        if (length == 0 && c == '-') return false;
        ++length;
    }
    return length != 0 && parts >= 2;
}

bool bundle_id(std::string_view option, const AppSettings& app, std::string_view project_name, std::string& out, std::string& error) {
    if (!option.empty() && is_reserved_jage_bundle_id(option)) {
        error = "--bundle-id " + std::string(option) + " is reserved for the JAGE engine (io.jage and io.jage.*): choose another bundle identifier";
        return false;
    }
    if (!option.empty() && !valid_bundle_id(option)) {
        error = "--bundle-id " + std::string(option) + " is no bundle identifier: letters, digits and hyphens in two or more parts joined by periods (de.silentfuture.game)";
        return false;
    }
    out = !option.empty() ? std::string(option) : !app.ios_bundle_id.empty() ? app.ios_bundle_id : default_bundle_id(project_name);
    if (is_reserved_jage_bundle_id(out)) {
        error = "derived bundle identifier " + out + " is reserved for the JAGE engine: set player.ios.bundle_id or --bundle-id";
        return false;
    }
    return true;
}

std::span<const std::string_view> orientation_names() noexcept { return kOrientations; }
std::vector<std::string> default_orientations() { return {"landscape-left", "landscape-right"}; }

bool check_orientations(const std::vector<std::string>& names, std::string& error) {
    std::string known;
    for (const std::string_view o : kOrientations) known += (known.empty() ? "" : ", ") + std::string(o);
    if (names.empty()) { error = "player.orientations is empty: name one or more of " + known; return false; }
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (std::find(std::begin(kOrientations), std::end(kOrientations), names[i]) == std::end(kOrientations)) { error = "player.orientations names " + names[i] + ", which is none of " + known; return false; }
        if (std::find(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(i), names[i]) != names.begin() + static_cast<std::ptrdiff_t>(i)) { error = "player.orientations names " + names[i] + " twice"; return false; }
    }
    return true;
}

std::span<const IconFile> icon_files() noexcept { return kIcons; }

bool games_category(std::string_view category) noexcept {
    constexpr std::string_view kPrefix = "public.app-category.";
    if (!category.starts_with(kPrefix)) return false;
    const std::string_view kind = category.substr(kPrefix.size());
    return kind == "games" || kind.ends_with("-games");
}

namespace {
Object info_plist_object(const Bundle& b);
}

std::string info_plist(const Bundle& b) { return plist_text(Value(info_plist_object(b))); }

// Every key info_plist_object writes in any variant and condition: a package never sets one.
constexpr std::string_view kEngineKeys[] = {"CFBundleDevelopmentRegion", "CFBundleDisplayName", "CFBundleExecutable", "CFBundleIdentifier", "CFBundleInfoDictionaryVersion",
                                            "CFBundleName", "CFBundlePackageType", "CFBundleShortVersionString", "CFBundleVersion", "CFBundleSupportedPlatforms",
                                            "UIApplicationSceneManifest", "UIApplicationSupportsIndirectInputEvents", "ITSAppUsesNonExemptEncryption", "JAGEEngine", "JAGEEngineVersion", "JageBuildId", "JageHaptics",
                                            "NSHumanReadableCopyright", "LSApplicationCategoryType", "GCSupportsGameMode", "LSSupportsGameMode", "UIDeviceFamily", "CFBundleIconFile",
                                            "LSMinimumSystemVersion", "MinimumOSVersion", "LSRequiresIPhoneOS", "UIRequiredDeviceCapabilities", "UIRequiresFullScreen", "UIRequiresFullScreenIgnoredStartingWithVersion",
                                            "UISupportedInterfaceOrientations", "UISupportedInterfaceOrientations~ipad", "UILaunchScreen", "CFBundleIcons", "CFBundleIcons~ipad",
                                            "JageStorage", "NSUbiquitousContainers"};
enum class Shape : std::uint8_t { Text, Bool, Texts };
struct AllowedKey {
    std::string_view key;
    Shape shape;
    bool granted;  // tier 2: only with the project's ios_plist_grants for the package
};
// The keys a package may set ("Info.plist keys from packages"): tier 1 plain, tier 2 capabilities the project grants by name.
constexpr AllowedKey kAllowedKeys[] = {{"UIStatusBarHidden", Shape::Bool, false},
                                       {"UIViewControllerBasedStatusBarAppearance", Shape::Bool, false},
                                       {"UIStatusBarStyle", Shape::Text, false},
                                       {"CFBundleAllowMixedLocalizations", Shape::Bool, false},
                                       {"UIBackgroundModes", Shape::Texts, true},
                                       {"UIFileSharingEnabled", Shape::Bool, true},
                                       {"LSSupportsOpeningDocumentsInPlace", Shape::Bool, true},
                                       {"LSApplicationQueriesSchemes", Shape::Texts, true},
                                       {"NSBonjourServices", Shape::Texts, true}};
constexpr std::string_view kBackgroundModes[] = {"audio", "fetch", "processing", "remote-notification", "bluetooth-central", "location"};

std::span<const std::string_view> engine_plist_keys() noexcept { return kEngineKeys; }

bool check_package_plist_key(const PlistEntry& e, std::span<const std::string> grants, std::string& error) {
    const std::string at = "package " + e.owner + " names the Info.plist key " + e.key;
    if (e.key.starts_with("Jage")) { error = at + ", and the prefix Jage is the engine's"; return false; }
    if (e.key.ends_with("UsageDescription")) { error = at + ", a usage text, which comes only through ios.usage or player.usage"; return false; }
    if (std::ranges::find(kEngineKeys, e.key) != std::end(kEngineKeys)) { error = at + ", which the engine writes itself"; return false; }
    const auto allowed = std::ranges::find(kAllowedKeys, e.key, &AllowedKey::key);
    if (allowed == std::end(kAllowedKeys)) {
        std::string listed;
        for (const AllowedKey& k : kAllowedKeys) listed += (listed.empty() ? "" : ", ") + std::string(k.key);
        error = at + ", which is no key a package may set (" + listed + ")";
        return false;
    }
    const bool texts = e.value.type() == Type::Array && std::ranges::all_of(e.value.as_array(), [](const Value& x) { return x.type() == Type::String; });
    if ((allowed->shape == Shape::Text && e.value.type() != Type::String) || (allowed->shape == Shape::Bool && e.value.type() != Type::Bool) || (allowed->shape == Shape::Texts && !texts)) {
        error = at + " with a value that is no " + (allowed->shape == Shape::Text ? "text" : allowed->shape == Shape::Bool ? "boolean" : "list of texts");
        return false;
    }
    if (allowed->granted && std::ranges::find(grants, e.key) == grants.end()) {
        error = at + ", which the project grants by name: add \"ios_plist_grants\": [\"" + e.key + "\"] to the row of " + e.owner + " in project.json's dependencies";
        return false;
    }
    if (e.key == "UIBackgroundModes")
        for (const Value& m : e.value.as_array())
            if (std::ranges::find(kBackgroundModes, m.as_string()) == std::end(kBackgroundModes)) {
                std::string listed;
                for (const std::string_view k : kBackgroundModes) listed += (listed.empty() ? "" : ", ") + std::string(k);
                error = at + " with the background mode " + m.as_string() + ", which is none of " + listed;
                return false;
            }
    return true;
}

bool info_plist(const Bundle& b, std::span<const PlistEntry> extra, std::string& out, std::string& error) {
    Object d = info_plist_object(b);
    for (std::size_t i = 0; i < extra.size(); ++i) {
        const PlistEntry& e = extra[i];
        for (std::size_t k = 0; k < i; ++k)
            if (extra[k].key == e.key) { error = extra[k].owner == e.owner ? "package " + e.owner + " names the Info.plist key " + e.key + " twice" : "packages " + extra[k].owner + " and " + e.owner + " both name the Info.plist key " + e.key; return false; }
        if (std::ranges::any_of(d, [&](const auto& m) { return m.first == e.key; })) { error = "package " + e.owner + " names the Info.plist key " + e.key + ", which the engine writes itself"; return false; }
        d.emplace_back(e.key, e.value);
    }
    out = plist_text(Value(std::move(d)));
    return true;
}

bool usage_key(std::string_view key) noexcept {
    return std::ranges::any_of(kUsage, [&](const Usage& u) { return u.key == key; });
}
bool known_use(std::string_view use) noexcept {
    return std::ranges::any_of(kUsage, [&](const Usage& u) { return u.name == use; });
}

namespace {
Object info_plist_object(const Bundle& b) {
    const bool catalyst = b.variant == Variant::Catalyst;
    Object d;
    const auto text = [&](std::string_view key, std::string_view value) { d.emplace_back(std::string(key), Value(value)); };
    text("CFBundleDevelopmentRegion", "en");
    text("CFBundleDisplayName", b.app.name);
    text("CFBundleExecutable", b.executable);
    text("CFBundleIdentifier", b.bundle_id);
    text("CFBundleInfoDictionaryVersion", "6.0");
    text("CFBundleName", b.app.name);
    text("CFBundlePackageType", "APPL");
    text("CFBundleShortVersionString", b.app.version);
    text("CFBundleVersion", std::to_string(b.sequence));
    text("JAGEEngine", core::kProductName);
    text("JAGEEngineVersion", core::version_string());
    d.emplace_back("CFBundleSupportedPlatforms", Value(Array{Value(catalyst ? "MacOSX" : b.variant == Variant::Simulator ? "iPhoneSimulator" : "iPhoneOS")}));
    // one scene; its configuration and delegate come from the engine's application delegate (manual 04, "iOS")
    d.emplace_back("UIApplicationSceneManifest", Value(Object{{"UIApplicationSupportsMultipleScenes", Value(false)}}));
    // a mouse or trackpad clicks as a pointer, not as a finger: the engine gets the mouse (manual 04, "iOS")
    d.emplace_back("UIApplicationSupportsIndirectInputEvents", Value(true));
    // the libsodium and QUIC stack the engine links encrypt beyond the system's own
    d.emplace_back("ITSAppUsesNonExemptEncryption", Value(true));
    text("JageBuildId", b.build_id.substr(0, 12));
    // player.haptics: the device haptics backend drives the Taptic Engine only with it (manual 04, "Device haptics")
    if (b.app.haptics) d.emplace_back("JageHaptics", Value(true));
    if (b.storage.configured) {
        Object js;
        js.emplace_back("BackupSaves", Value(b.storage.backup_saves));
        js.emplace_back("ExcludeCacheFromBackup", Value(b.storage.exclude_cache_from_backup));
        if (!b.storage.exclude_from_backup.empty()) {
            Array paths;
            for (const std::string& p : b.storage.exclude_from_backup) paths.emplace_back(p);
            js.emplace_back("ExcludeFromBackup", Value(std::move(paths)));
        }
        d.emplace_back("JageStorage", Value(std::move(js)));
    }
    if (!b.storage.icloud_container.empty()) {
        Object entry;
        entry.emplace_back("NSUbiquitousContainerIsDocumentScopePublic", Value(b.storage.icloud_document_scope_public));
        entry.emplace_back("NSUbiquitousContainerName", Value(b.app.name));
        entry.emplace_back("NSUbiquitousContainerSupportedFolderLevels", Value(b.storage.icloud_folder_levels));
        d.emplace_back("NSUbiquitousContainers", Value(Object{{b.storage.icloud_container, Value(std::move(entry))}}));
    }
    if (!b.app.copyright.empty()) text("NSHumanReadableCopyright", b.app.copyright);
    for (const auto& [what, reason] : b.app.usage)
        for (const Usage& u : kUsage) if (u.name == what) text(u.key, reason);
    // the system turns Game Mode on for a game: its category and the keys of both system generations (manual 28, "Game Mode")
    if (!b.app.category.empty()) text("LSApplicationCategoryType", b.app.category);
    if (games_category(b.app.category)) {
        d.emplace_back("GCSupportsGameMode", Value(true));
        d.emplace_back("LSSupportsGameMode", Value(true));
    }
    if (catalyst) {
        // the Mac idiom: a point is a Mac point, no iPad scaling
        d.emplace_back("UIDeviceFamily", Value(Array{Value(6)}));
        text("CFBundleIconFile", "AppIcon");
        text("LSMinimumSystemVersion", kCatalystMinimumSystem);
    } else {
        d.emplace_back("UIDeviceFamily", Value(Array{Value(1), Value(2)}));
        text("MinimumOSVersion", kMinimumOs);
        d.emplace_back("LSRequiresIPhoneOS", Value(true));
        Array capabilities{Value("arm64"), Value("metal")};
        if (b.app.ios_ar == "required") capabilities.emplace_back("arkit");
        d.emplace_back("UIRequiredDeviceCapabilities", Value(std::move(capabilities)));
        Array orientations;
        const std::vector<std::string> names = b.orientations.empty() ? default_orientations() : b.orientations;
        for (std::size_t i = 0; i < std::size(kOrientations); ++i)
            if (std::find(names.begin(), names.end(), kOrientations[i]) != names.end()) orientations.emplace_back(kOrientationKeys[i]);
        // fewer than four orientations: the whole screen, where a geometry request turns the scene (manual 28, "The bundle")
        if (orientations.size() < std::size(kOrientations)) {
            d.emplace_back("UIRequiresFullScreen", Value(true));
            text("UIRequiresFullScreenIgnoredStartingWithVersion", kFullScreenIgnoredFrom);
        }
        d.emplace_back("UISupportedInterfaceOrientations", Value(orientations));
        d.emplace_back("UISupportedInterfaceOrientations~ipad", Value(std::move(orientations)));
        // the launch screen fills with the splash background colour from Assets.car so the start reads as one phase
        d.emplace_back("UILaunchScreen", Value(Object{{"UIColorName", Value(kLaunchColorName)}}));
        Array phone, pad;
        phone.emplace_back("AppIcon60x60");
        pad = Array{Value("AppIcon60x60"), Value("AppIcon76x76"), Value("AppIcon83.5x83.5")};
        d.emplace_back("CFBundleIcons", Value(Object{{"CFBundlePrimaryIcon", Value(Object{{"CFBundleIconFiles", Value(std::move(phone))}})}}));
        d.emplace_back("CFBundleIcons~ipad", Value(Object{{"CFBundlePrimaryIcon", Value(Object{{"CFBundleIconFiles", Value(std::move(pad))}})}}));
    }
    return d;
}
}  // namespace

std::string plist_text(const Value& root) {
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n";
    write_value(root, 0, out);
    return out + "</plist>\n";
}

bool parse_plist(std::string_view text, Value& out, std::string& error) {
    Reader r(text);
    return r.document(out, error);
}

namespace {

// the bytes of a property list's <data>, whose text is base64 without line breaks
bool base64_bytes(std::string_view text, std::vector<std::uint8_t>& out) {
    out.clear();
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char c : text) {
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else return false;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xffu));
        }
    }
    return true;
}

std::string upper_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const std::uint8_t b : bytes) { out.push_back(kHex[b >> 4]); out.push_back(kHex[b & 15]); }
    return out;
}

std::string first_string(const Value* v) {
    return v != nullptr && v->type() == Type::Array && !v->as_array().empty() && v->as_array()[0].type() == Type::String ? v->as_array()[0].as_string() : std::string();
}

}  // namespace

bool read_profile(std::string_view plist, Profile& out, std::string& error) {
    out = Profile{};
    Value v;
    if (!parse_plist(plist, v, error)) { error = "the provisioning profile is no property list: " + error; return false; }
    if (v.type() != Type::Object) { error = "the provisioning profile holds no dictionary"; return false; }
    const auto str = [&](const Value* x) { return x != nullptr && x->type() == Type::String ? x->as_string() : std::string(); };
    out.name = str(v.find("Name"));
    out.uuid = str(v.find("UUID"));
    out.expiration = str(v.find("ExpirationDate"));
    out.team = first_string(v.find("TeamIdentifier"));
    out.prefix = first_string(v.find("ApplicationIdentifierPrefix"));
    const std::string label = "the provisioning profile \"" + out.name + "\"";
    if (out.team.empty()) { error = label + " names no TeamIdentifier"; return false; }
    if (out.prefix.empty()) { error = label + " names no ApplicationIdentifierPrefix"; return false; }
    if (const Value* all = v.find("ProvisionsAllDevices"); all != nullptr && all->type() == Type::Bool) out.all_devices = all->as_bool();
    if (const Value* d = v.find("ProvisionedDevices"); d != nullptr && d->type() == Type::Array)
        for (const Value& x : d->as_array()) if (x.type() == Type::String) out.devices.push_back(x.as_string());
    if (const Value* certs = v.find("DeveloperCertificates"); certs != nullptr && certs->type() == Type::Array)
        for (const Value& x : certs->as_array()) {
            std::vector<std::uint8_t> der;
            if (x.type() != Type::String || !base64_bytes(x.as_string(), der) || der.empty()) { error = label + " holds a DeveloperCertificates entry that is no certificate"; return false; }
            out.certificates.push_back(upper_hex(core::sha1(der)));
        }
    const Value* e = v.find("Entitlements");
    if (e == nullptr || e->type() != Type::Object) { error = label + " has no Entitlements dictionary"; return false; }
    out.entitlements = *e;
    out.application_identifier = str(e->find("application-identifier"));
    if (out.application_identifier.empty()) { error = label + " names no application-identifier in its Entitlements"; return false; }
    if (out.expiration.empty()) { error = label + " names no ExpirationDate"; return false; }
    return true;
}

bool check_profile(const Profile& p, std::string_view bundle, std::string_view team, std::string_view now_utc, std::string& error) {
    const std::string label = "the provisioning profile \"" + p.name + "\"";
    if (!team.empty() && p.team != team) { error = label + " is of the team " + p.team + ", not of --team " + std::string(team); return false; }
    // the identifier's prefix is ApplicationIdentifierPrefix, which is the team id on current accounts and another one on older ones
    const std::string prefix = p.prefix + ".";
    const std::string_view id = p.application_identifier;
    bool matches = false;
    if (id.starts_with(prefix)) {
        const std::string_view pattern = id.substr(prefix.size());
        matches = pattern == bundle || pattern == "*" || (pattern.ends_with(".*") && bundle.starts_with(pattern.substr(0, pattern.size() - 1)));
    }
    if (!matches) { error = label + " signs the application identifier " + p.application_identifier + ", which is not the bundle identifier " + std::string(bundle) + " with the prefix " + p.prefix + ": make a profile for " + std::string(bundle) + " or build with --bundle-id"; return false; }
    // both are UTC in the same fixed form, so the text order is the time order
    if (std::string_view(p.expiration) <= now_utc) { error = label + " expired on " + p.expiration + ": download a new one (Xcode > Settings > Accounts, or the developer portal)"; return false; }
    return true;
}

bool grants_task_allow(const Profile& p) {
    const core::json::Value* v = p.entitlements.find("get-task-allow");
    return v != nullptr && v->type() == core::json::Type::Bool && v->as_bool();
}

bool check_profile_entitlements(const Profile& p, std::string_view identity_name, bool release, std::string& error) {
    if (!grants_task_allow(p)) return true;
    const std::string label = "the provisioning profile \"" + p.name + "\" is a development profile (it grants get-task-allow)";
    if (release) { error = label + ": a --release build is signed for distribution, take an App Store or ad hoc distribution profile (manual 28, \"Platform signatures\")"; return false; }
    if (identity_name.starts_with("Apple Development:") || identity_name.starts_with("iPhone Developer:")) return true;
    error = label + ", which signs with an Apple Development identity, not \"" + std::string(identity_name) + "\" (manual 28, \"Platform signatures\")";
    return false;
}

bool check_profile_identity(const Profile& p, std::string_view hash, std::string_view name, std::string& error) {
    if (std::find(p.certificates.begin(), p.certificates.end(), hash) != p.certificates.end()) return true;
    error = "the identity \"" + std::string(name) + "\" (" + std::string(hash) + ") is not among the " + std::to_string(p.certificates.size()) + " certificates of the provisioning profile \"" + p.name +
            "\": a device installs only a bundle signed with one of them; make the profile with this certificate (Xcode's automatic signing or the developer portal) or sign with the profile's identity";
    return false;
}

bool check_profile_device(const Profile& p, std::string_view udid, std::string& error) {
    if (p.all_devices || std::find(p.devices.begin(), p.devices.end(), udid) != p.devices.end()) return true;
    error = "the provisioning profile \"" + p.name + "\" does not provision the device " + std::string(udid) + " (it lists " + std::to_string(p.devices.size()) +
            "): register the device in the team and download the profile again (manual 28, \"A device for the first time\")";
    return false;
}

Value bundle_entitlements(const Profile& p, std::string_view bundle) {
    Value e = p.entitlements;
    const std::string concrete = p.prefix + "." + std::string(bundle);
    e.set("application-identifier", Value(concrete));
    // a keychain group of the profile's wildcard becomes the app's own, as Xcode's $(AppIdentifierPrefix)$(CFBundleIdentifier)
    if (Value* groups = e.find("keychain-access-groups"); groups != nullptr && groups->type() == Type::Array)
        for (Value& g : groups->as_array())
            if (g.type() == Type::String && g.as_string().ends_with("*")) {
                const std::string_view head = std::string_view(g.as_string()).substr(0, g.as_string().size() - 1);
                if (std::string_view(concrete).starts_with(head)) g = Value(concrete);
            }
    return e;
}

bool detail::pick_identity(const std::vector<codesign::Report>& listed, std::string_view wanted, Identity& found, std::string& error) {
    std::string list;
    for (const codesign::Report& i : listed) list += (list.empty() ? "" : ", ") + ("\"" + i.signer + "\" " + i.digest);
    const std::vector<codesign::Report> hits = codesign::match_identity(listed, wanted);
    if (hits.size() == 1) { found = Identity{hits[0].digest, hits[0].signer}; return true; }
    if (hits.size() > 1) {
        std::string named;
        for (const codesign::Report& i : hits) named += (named.empty() ? "" : ", ") + ("\"" + i.signer + "\" " + i.digest);
        error = "--identity \"" + std::string(wanted) + "\" names " + std::to_string(hits.size()) + " code signing identities of this Mac (" + named + "): name one by its SHA-1";
        return false;
    }
    error = "--identity \"" + std::string(wanted) + "\" is no code signing identity of this Mac (security find-identity -v -p codesigning lists " + (listed.empty() ? std::string("none") : list) +
            "): add the team's Apple ID in Xcode > Settings > Accounts and create an Apple Development certificate there (manual 28, \"A device for the first time\")";
    return false;
}

bool find_identity(std::string_view listing, std::string_view wanted, Identity& found, std::string& error) {
    return detail::pick_identity(codesign::parse_identities(codesign::Kind::AppleBundle, listing), wanted, found, error);
}

std::string exit_line_text(int code, std::string_view nonce) { return "platform: jage_ios_main returned " + std::to_string(code) + " (launch " + std::string(nonce) + ")"; }

bool exit_line(std::string_view text, std::string_view nonce, int& code) noexcept {
    constexpr std::string_view kMarker = "platform: jage_ios_main returned ";
    if (nonce.empty()) return false;
    bool found = false;
    // the last such line counts
    for (std::size_t at = text.find(kMarker); at != std::string_view::npos; at = text.find(kMarker, at + 1)) {
        // the platform layer's line, never a part of another one
        if (at != 0 && text[at - 1] != '\n') continue;
        std::size_t i = at + kMarker.size();
        const bool negative = i < text.size() && text[i] == '-';
        if (negative) ++i;
        int n = 0, digits = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 6) { n = n * 10 + (text[i++] - '0'); ++digits; }
        const std::string tail = " (launch " + std::string(nonce) + ")";
        if (digits == 0 || text.substr(i, tail.size()) != tail) continue;
        i += tail.size();
        if (i < text.size() && text[i] == '\r') ++i;
        if (i < text.size() && text[i] != '\n') continue;
        code = negative ? -n : n;
        found = true;
    }
    return found;
}

namespace {
std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) noexcept {
    return at + 4 <= b.size() ? static_cast<std::uint32_t>(b[at]) | static_cast<std::uint32_t>(b[at + 1]) << 8 | static_cast<std::uint32_t>(b[at + 2]) << 16 | static_cast<std::uint32_t>(b[at + 3]) << 24 : 0;
}
}  // namespace

bool macho_build_version(std::span<const std::uint8_t> b, std::uint32_t& platform, std::string& minimum) {
    platform = 0;
    minimum.clear();
    if (b.size() >= 8 && b[0] == 0xca && b[1] == 0xfe && b[2] == 0xba && b[3] == 0xbe) {
        // a universal file: the arm64 slice, the one machine an iOS, simulator or Catalyst bundle runs here
        const auto be = [&](std::size_t at) { return at + 4 <= b.size() ? std::uint32_t{b[at]} << 24 | std::uint32_t{b[at + 1]} << 16 | std::uint32_t{b[at + 2]} << 8 | std::uint32_t{b[at + 3]} : 0u; };
        const std::uint32_t count = be(4);
        for (std::uint32_t i = 0; i < count && i < 64; ++i) {
            const std::size_t at = 8 + std::size_t{i} * 20;
            if (be(at) != 0x0100000cu) continue;
            const std::size_t offset = be(at + 8), size = be(at + 12);
            if (offset > b.size() || size > b.size() - offset) return false;
            return macho_build_version(b.subspan(offset, size), platform, minimum);
        }
        return false;
    }
    if (le32(b, 0) != 0xfeedfacf) return false;
    const std::uint32_t count = le32(b, 16);
    std::size_t at = 32;
    for (std::uint32_t i = 0; i < count && at + 8 <= b.size(); ++i) {
        const std::uint32_t command = le32(b, at), size = le32(b, at + 4);
        if (size < 8 || size > b.size() - at) return false;
        if (command == 0x32 && size >= 16) {
            platform = le32(b, at + 8);
            const std::uint32_t v = le32(b, at + 12);
            minimum = std::to_string(v >> 16) + "." + std::to_string((v >> 8) & 0xff) + ((v & 0xff) != 0 ? "." + std::to_string(v & 0xff) : std::string());
            return true;
        }
        at += size;
    }
    return false;
}

bool metal_library_target(std::span<const std::uint8_t> b, std::uint32_t& platform, std::uint32_t& os_major) noexcept {
    // "MTLB", at byte 11 the Mach-O platform (macOS's with the high bit set), at byte 12 the system's major version
    if (b.size() < 16 || b[0] != 'M' || b[1] != 'T' || b[2] != 'L' || b[3] != 'B') return false;
    platform = b[11] & 0x7fu;
    os_major = b[12];
    return true;
}

}  // namespace jage::build::ios
