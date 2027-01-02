// A built game as an application: the settings that name it, Info.plist, the icon, the bundle's layout and its signature (manual 28).
#include "jage/build/app.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

#include "jage/assets/app_icon.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/vector.hpp"
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"

namespace jage::build {
namespace {

using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kFields[] = {"product_name", "company_name", "version", "bundle_identifier", "category", "copyright", "icon",
                                        "usage.camera", "usage.local_network", "usage.microphone", "usage.photo_library", "usage.photo_album", "android_package", "orientation", "android_kiosk", "android_bundle", "android_asset_packs", "windows_10", "android_test_only", "android_former_activity", "android_admin_receiver", "android_data_folder", "android_ar", "android_icon_foreground", "android_icon_background", "android_icon_monochrome", "android_abis", "ios_ar", "keep_screen_on", "android_fullscreen", "android_edge_touches", "speech", "share", "haptics",
                                        "ios.bundle_id", "orientations", "drawable_scale", "suspend_save_seconds"};
// the other members of settings.player: the host, the code build and the exporters read them
constexpr std::string_view kPlayerKeys[] = {"application_identifiers", "default_width", "default_height", "fullscreen", "vsync", "run_in_background", "system_failure", "crash_records", "hardware_test_endpoint", "hardware_test_target_fps", "auto_tier", "frame_rate_policy", "late_input", "quit_grace_seconds",
                                            "annotate_hotkey", "annotate_clip_seconds", "annotate_clip_width", "fail_on", "intended_streaming", "run_protocol", "protocol_interval", "assemblies", "modules", "libraries", "census_modules", "native_libraries", "steam_app_id",
                                            "android_java", "android_graphics", "android_graphics_classes", "android_drivers", "android_textures", "back_default", "controller_mappings"};
constexpr auto kSection = core::join_keys(kFields, kPlayerKeys);
JAGE_SETTINGS_SECTION("player", kSection);
// the uses a game names with the reason the system shows (player.usage)
constexpr std::string_view kUsage[] = {"camera", "local_network", "microphone", "photo_library", "photo_album"};
constexpr std::string_view kCategoryPrefix = "public.app-category.";
constexpr std::uint32_t kIcnsSizes[] = {16, 32, 64, 128, 256, 512, 1024};
constexpr std::uint32_t kIconSourceSize = 1024;
constexpr std::size_t kLongestFileName = 200;  // in bytes: a file system takes 255, and a build adds an extension
// the folders a build writes beside its program
constexpr std::string_view kLayoutNames[] = {"cache", "content", "csharp", "dotnet", "fonts", "game", "icons", "modules", "packs", "shader-dependencies", "shaders", "worlds"};

bool string_of(const Value* player, std::string_view key, std::string& out, std::string& error) {
    out.clear();
    const Value* v = player != nullptr ? player->find(key) : nullptr;
    if (v == nullptr || v->is_null()) return true;
    if (v->type() != Type::String) { error = "player." + std::string(key) + " is not a string"; return false; }
    out = v->as_string();
    return true;
}

// Apple's rule for a bundle identifier: letters, digits, hyphens and periods; reverse DNS needs two parts or more.
bool valid_identifier(std::string_view id) noexcept {
    if (is_reserved_jage_bundle_id(id)) return false;
    std::size_t parts = 1, length = 0;
    for (const char c : id) {
        if (c == '.') { if (length == 0) return false; ++parts; length = 0; continue; }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
        ++length;
    }
    return length != 0 && parts >= 2;
}

std::string slug(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back(c);
        else if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else if (!out.empty() && out.back() != '-') out.push_back('-');
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out.empty() ? std::string("game") : out;
}

bool inside_project(std::string_view path) {
    std::string folded, error;
    return platform::fold_relative(path, folded, error);
}


// A square RGBA8 image scaled down to size x size: the area average of the premultiplied pixels, in whole numbers.
assets::Image scale_down(const assets::Image& src, std::uint32_t size) {
    assets::Image out;
    out.width = out.height = size;
    out.format = assets::PixelFormat::RGBA8;
    out.srgb = src.srgb;
    out.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    const std::uint64_t from = src.width, to = size;
    // on a grid of from x to steps a source pixel is `to` wide and a target pixel `from`: their overlap is the weight
    const auto overlap = [&](std::uint64_t source, std::uint64_t target) {
        const std::uint64_t lo = std::max(source * to, target * from), hi = std::min((source + 1) * to, (target + 1) * from);
        return hi > lo ? hi - lo : 0;
    };
    for (std::uint64_t y = 0; y < to; ++y) {
        const std::uint64_t y0 = y * from / to, y1 = ((y + 1) * from + to - 1) / to;
        for (std::uint64_t x = 0; x < to; ++x) {
            const std::uint64_t x0 = x * from / to, x1 = ((x + 1) * from + to - 1) / to;
            std::uint64_t alpha = 0, colour[3] = {0, 0, 0};
            for (std::uint64_t sy = y0; sy < y1; ++sy) {
                const std::uint64_t wy = overlap(sy, y);
                for (std::uint64_t sx = x0; sx < x1; ++sx) {
                    const std::uint8_t* p = src.pixels.data() + (sy * from + sx) * 4;
                    const std::uint64_t weight = wy * overlap(sx, x) * p[3];
                    alpha += weight;
                    for (int c = 0; c < 3; ++c) colour[c] += weight * p[c];
                }
            }
            std::uint8_t* d = out.pixels.data() + (y * to + x) * 4;
            const std::uint64_t total = from * from;
            for (int c = 0; c < 3; ++c) d[c] = alpha == 0 ? 0 : static_cast<std::uint8_t>((colour[c] + alpha / 2) / alpha);
            d[3] = static_cast<std::uint8_t>((alpha + total / 2) / total);
        }
    }
    return out;
}

assets::Image mac_icon(const assets::Image& mark, std::uint32_t size) {
    const auto [inset, side, radius] = platform::mac_icon_grid(size);
    const auto plate = scale_down(mark, side);
    assets::Image out;
    out.width = out.height = size;
    out.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < side; ++y) {
        for (std::uint32_t x = 0; x < side; ++x) {
            const auto dx = std::min(x, side - 1 - x), dy = std::min(y, side - 1 - y);
            const auto* src = plate.pixels.data() + (y * side + x) * 4;
            auto* dst = out.pixels.data() + ((y + inset) * size + x + inset) * 4;
            std::copy_n(src, 4, dst);
            if (dx >= radius || dy >= radius) continue;
            unsigned covered = 0;
            for (unsigned j = 1; j < 8; j += 2)
                for (unsigned i = 1; i < 8; i += 2) {
                    const auto a = 8 * (radius - dx) - i, b = 8 * (radius - dy) - j;
                    if (a * a + b * b <= 64 * radius * radius) ++covered;
                }
            dst[3] = static_cast<std::uint8_t>((src[3] * covered + 8) / 16);
        }
    }
    return out;
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// a setting's value, or the default an exporter derives for it when it is unset
std::string derived_setting(std::string_view field, const std::string& value, const AppSettings& s) {
    if (!value.empty()) return value;
    for (const Exporter* e : exporters()) if (std::string d = e->derived_setting(field, s); !d.empty()) return d;
    return {};
}

}  // namespace

bool is_reserved_jage_bundle_id(std::string_view id) noexcept {
    constexpr std::string_view kRoot = "io.jage";
    if (id.size() < kRoot.size() || (id.size() > kRoot.size() && id[kRoot.size()] != '.')) return false;
    return std::equal(kRoot.begin(), kRoot.end(), id.begin(), [](char r, char c) { return r == (c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c); });
}

bool read_suspend_save_seconds(const Value& project_settings, float& seconds, bool& set, std::string& error) {
    seconds = 2;
    set = false;
    const Value* player = project_settings.find("player");
    const Value* save = player != nullptr && player->type() == Type::Object ? player->find("suspend_save_seconds") : nullptr;
    if (save == nullptr || save->is_null()) return true;
    if (!save->is_number() || !(save->as_double() >= 0.1 && save->as_double() <= 30)) { error = "player.suspend_save_seconds takes seconds from 0.1 to 30"; return false; }
    seconds = static_cast<float>(save->as_double());
    set = true;
    return true;
}

bool read_hardware_test_settings(const Value& settings, HardwareTestSettings& out, std::string& error) {
    out = {};
    const Value* player = settings.find("player");
    if (!player) return true;
    if (const Value* automatic = player->find("auto_tier")) {
        if (automatic->type() != Type::Bool) { error = "player.auto_tier takes true or false"; return false; }
        out.auto_tier = automatic->as_bool();
    }
    if (const Value* fps = player->find("hardware_test_target_fps")) {
        if (!fps->is_number() || !(fps->as_double() >= 1 && fps->as_double() <= 1000)) {
            error = "player.hardware_test_target_fps takes a number from 1 to 1000";
            return false;
        }
        out.target_fps = fps->as_double();
    }
    return true;
}

bool read_app_settings(const Value& project_settings, std::string_view project_name, AppSettings& out, std::string& error) {
    out = AppSettings{};
    const Value* player = project_settings.find("player");
    if (player != nullptr && player->type() != Type::Object) { error = "player is not an object"; return false; }
    HardwareTestSettings hardware;
    if (!read_hardware_test_settings(project_settings, hardware, error)) return false;
    std::string identifier, category;
    if (!string_of(player, "product_name", out.name, error) || !string_of(player, "company_name", out.company, error) || !string_of(player, "version", out.version, error) ||
        !string_of(player, "bundle_identifier", identifier, error) || !string_of(player, "category", category, error) || !string_of(player, "copyright", out.copyright, error) ||
        !string_of(player, "icon", out.icon, error) || !string_of(player, "android_package", out.android_package, error) || !string_of(player, "orientation", out.orientation, error) || !string_of(player, "android_ar", out.android_ar, error) || !string_of(player, "ios_ar", out.ios_ar, error) ||
        !string_of(player, "android_icon_foreground", out.android_icon_foreground, error) || !string_of(player, "android_icon_background", out.android_icon_background, error) ||
        !string_of(player, "android_icon_monochrome", out.android_icon_monochrome, error) || !string_of(player, "android_former_activity", out.android_former_activity, error) ||
        !string_of(player, "android_admin_receiver", out.android_admin_receiver, error) || !string_of(player, "android_data_folder", out.android_data_folder, error)) return false;
    if (!out.android_data_folder.empty() && !platform::valid_android_data_folder(out.android_data_folder)) {
        error = "player.android_data_folder is " + out.android_data_folder + ": a folder name of letters, digits, '-', '_' and '.' that starts with a letter or a digit";
        return false;
    }
    if (const Value* kiosk = player != nullptr ? player->find("android_kiosk") : nullptr; kiosk != nullptr && !kiosk->is_null()) {
        if (kiosk->type() != Type::Bool) { error = "player.android_kiosk is not a boolean"; return false; }
        out.android_kiosk = kiosk->as_bool();
    }
    for (const auto& [key, field] : {std::pair<std::string_view, bool*>{"android_bundle", &out.android_bundle}, {"android_asset_packs", &out.android_asset_packs}, {"windows_10", &out.windows_10}}) {
        const Value* v = player != nullptr ? player->find(key) : nullptr;
        if (v == nullptr || v->is_null()) continue;
        if (v->type() != Type::Bool) { error = "player." + std::string(key) + " is not a boolean"; return false; }
        *field = v->as_bool();
    }
    if (const Value* only = player != nullptr ? player->find("android_test_only") : nullptr; only != nullptr && !only->is_null()) {
        if (only->type() != Type::Bool) { error = "player.android_test_only is not a boolean"; return false; }
        out.android_test_only = only->as_bool();
    }
    out.keep_screen_on = out.android_kiosk;
    if (const Value* on = player != nullptr ? player->find("keep_screen_on") : nullptr; on != nullptr && !on->is_null()) {
        if (on->type() != Type::Bool) { error = "player.keep_screen_on is not a boolean"; return false; }
        out.keep_screen_on = on->as_bool();
    }
    if (const Value* full = player != nullptr ? player->find("android_fullscreen") : nullptr; full != nullptr && !full->is_null()) {
        if (full->type() != Type::Bool) { error = "player.android_fullscreen is not a boolean"; return false; }
        out.android_fullscreen = full->as_bool();
    }
    if (const Value* edges = player != nullptr ? player->find("android_edge_touches") : nullptr; edges != nullptr && !edges->is_null()) {
        if (edges->type() != Type::Bool) { error = "player.android_edge_touches is not a boolean"; return false; }
        out.android_edge_touches = edges->as_bool();
    }
    if (const Value* speech = player != nullptr ? player->find("speech") : nullptr; speech != nullptr && !speech->is_null()) {
        if (speech->type() != Type::Bool) { error = "player.speech is not a boolean"; return false; }
        out.speech = speech->as_bool();
    }
    if (const Value* share = player != nullptr ? player->find("share") : nullptr; share != nullptr && !share->is_null()) {
        if (share->type() != Type::Bool) { error = "player.share is not a boolean"; return false; }
        out.share = share->as_bool();
    }
    if (const Value* haptics = player != nullptr ? player->find("haptics") : nullptr; haptics != nullptr && !haptics->is_null()) {
        if (haptics->type() != Type::Bool) { error = "player.haptics is not a boolean"; return false; }
        out.haptics = haptics->as_bool();
    }
    if (const Value* ios = player != nullptr ? player->find("ios") : nullptr; ios != nullptr && !ios->is_null()) {
        if (ios->type() != Type::Object) { error = "player.ios is not an object"; return false; }
        if (!string_of(ios, "bundle_id", out.ios_bundle_id, error)) { error = "player.ios.bundle_id is not a string"; return false; }
    }
    if (const Value* list = player != nullptr ? player->find("android_abis") : nullptr; list != nullptr && !list->is_null()) {
        if (list->type() != Type::Array) { error = "player.android_abis is not a list of Android ABIs"; return false; }
        for (const Value& abi : list->as_array()) {
            if (abi.type() != Type::String) { error = "player.android_abis holds a value that is not a string"; return false; }
            out.android_abis.push_back(abi.as_string());
        }
        if (out.android_abis.empty()) { error = "player.android_abis is empty: leave it out for arm64-v8a and armeabi-v7a, or name the ABIs"; return false; }
    }
    if (const Value* list = player != nullptr ? player->find("orientations") : nullptr; list != nullptr && !list->is_null()) {
        if (list->type() != Type::Array) { error = "player.orientations is not a list of orientations"; return false; }
        for (const Value& o : list->as_array()) {
            if (o.type() != Type::String) { error = "player.orientations holds a value that is not a string"; return false; }
            out.orientations.push_back(o.as_string());
        }
        if (out.orientations.empty()) { error = "player.orientations is empty: leave it out for both landscapes, or name the orientations"; return false; }
    }
    if (const Value* scale = player != nullptr ? player->find("drawable_scale") : nullptr; scale != nullptr && !scale->is_null()) {
        if (!scale->is_number()) { error = "player.drawable_scale is not a number: it takes a share of the display's pixels per point from 0.25 to 1"; return false; }
        const double share = scale->as_double();
        if (!platform::valid_drawable_scale(share)) {
            char text[32];
            const auto written = std::to_chars(text, text + sizeof text, share);
            error = "player.drawable_scale is " + std::string(text, written.ptr) + ": it takes a share of the display's pixels per point from 0.25 to 1";
            return false;
        }
        out.drawable_scale = static_cast<float>(share);
    }
    if (!read_suspend_save_seconds(project_settings, out.suspend_save_seconds, out.suspend_save_seconds_set, error)) return false;
    if (out.name.empty()) out.name = std::string(project_name);
    out.version_set = !out.version.empty();
    if (out.version.empty()) out.version = std::string(core::kDefaultProductVersion);
    if (!identifier.empty() && is_reserved_jage_bundle_id(identifier)) { error = "player.bundle_identifier " + identifier + " is reserved for the JAGE engine (io.jage and io.jage.*): set another player.bundle_identifier"; return false; }
    if (!identifier.empty() && !valid_identifier(identifier)) { error = "player.bundle_identifier " + identifier + " is no reverse DNS name: letters, digits and hyphens in two or more parts joined by periods (com.example.game)"; return false; }
    // a project may name its desktop identifier here
    if (identifier.empty() && player != nullptr)
        if (const Value* ids = player->find("application_identifiers"))
            if (const Value* standalone = ids->find("Standalone"); standalone != nullptr && standalone->type() == Type::String) {
                if (is_reserved_jage_bundle_id(standalone->as_string())) { error = "player.application_identifiers.Standalone " + standalone->as_string() + " is reserved for the JAGE engine (io.jage and io.jage.*): set player.bundle_identifier"; return false; }
                if (valid_identifier(standalone->as_string())) identifier = standalone->as_string();
            }
    out.identifier_derived = identifier.empty();
    out.identifier = identifier.empty() ? "com." + slug(out.company.empty() ? out.name : out.company) + "." + slug(out.name) : identifier;
    if (is_reserved_jage_bundle_id(out.identifier)) { error = "derived bundle identifier " + out.identifier + " is reserved for the JAGE engine: set player.bundle_identifier"; return false; }
    if (category.empty()) category = "games";
    if (category.find('.') == std::string::npos) category = std::string(kCategoryPrefix) + category;
    const std::string_view kind = category.starts_with(kCategoryPrefix) ? std::string_view(category).substr(kCategoryPrefix.size()) : std::string_view();
    if (kind.empty() || !std::all_of(kind.begin(), kind.end(), [](char c) { return (c >= 'a' && c <= 'z') || c == '-'; })) {
        error = "player.category " + category + " is no Apple application category: games, action-games, strategy-games or the full public.app-category.<name>";
        return false;
    }
    out.category = category;
    // the settings a platform reads are checked by its exporter
    for (const Exporter* e : exporters()) if (!e->check_settings(out, error)) return false;
    if (!out.icon.empty() && !inside_project(out.icon)) { error = "player.icon names " + out.icon + ", not a path inside the project"; return false; }
    const std::pair<std::string_view, const std::string*> layers[] = {{"android_icon_foreground", &out.android_icon_foreground}, {"android_icon_background", &out.android_icon_background},
                                                                       {"android_icon_monochrome", &out.android_icon_monochrome}};
    for (const auto& [key, named] : layers) {
        const std::string& layer = *named;
        if (layer.empty()) continue;
        if (key == "android_icon_background" && layer[0] == '#') {
            if (!valid_icon_colour(layer)) { error = "player.android_icon_background " + layer + " is no colour: # and six hexadecimal digits (#1A73E8), or an image below the project"; return false; }
        } else if (valid_icon_colour(layer) && key != "android_icon_background") {
            error = "player." + std::string(key) + " " + layer + " is a colour: only the background takes a colour";
            return false;
        } else if (!inside_project(layer)) {
            error = "player." + std::string(key) + " names " + layer + ", not a path inside the project";
            return false;
        }
    }
    if (const Value* usage = player != nullptr ? player->find("usage") : nullptr; usage != nullptr && !usage->is_null()) {
        if (usage->type() != Type::Object) { error = "player.usage is not an object"; return false; }
        for (const auto& [what, reason] : usage->as_object()) {
            const bool known = std::any_of(std::begin(kUsage), std::end(kUsage), [&](std::string_view u) { return u == what; });
            if (!known || reason.type() != Type::String || reason.as_string().empty()) { error = "player.usage." + what + " is not a use with its reason as text: the uses are camera, local_network, microphone, photo_library and photo_album"; return false; }
            out.usage.emplace_back(what, reason.as_string());
        }
        std::sort(out.usage.begin(), out.usage.end());
    }
    return true;
}

Value app_settings_json(const AppSettings& s) {
    core::json::Array orientations, android_abis;
    for (const std::string& o : s.orientations.empty() ? std::vector<std::string>{"landscape-left", "landscape-right"} : s.orientations) orientations.emplace_back(o);
    for (const std::string& a : s.android_abis.empty() ? std::vector<std::string>{"arm64-v8a", "armeabi-v7a"} : s.android_abis) android_abis.emplace_back(a);
    Object usage;
    for (const auto& [what, reason] : s.usage) usage.emplace_back(what, Value(reason));
    Value out(Object{{"product_name", Value(s.name)}, {"company_name", Value(s.company)}, {"version", Value(s.version)}, {"bundle_identifier", Value(s.identifier)},
                        {"bundle_identifier_derived", Value(s.identifier_derived)}, {"category", Value(s.category)}, {"copyright", Value(s.copyright)}, {"icon", Value(s.icon)},
                        {"usage", Value(std::move(usage))}, {"android_package", Value(derived_setting("android_package", s.android_package, s))},
                        {"orientation", Value(s.orientation.empty() ? std::string("unspecified") : s.orientation)}, {"android_kiosk", Value(s.android_kiosk)}, {"android_test_only", Value(s.android_test_only)}, {"android_ar", Value(s.android_ar)},
                        {"android_abis", Value(std::move(android_abis))},
                        {"keep_screen_on", Value(s.keep_screen_on)}, {"android_fullscreen", Value(s.android_fullscreen)}, {"android_edge_touches", Value(s.android_edge_touches)}, {"speech", Value(s.speech)}, {"share", Value(s.share)}, {"haptics", Value(s.haptics)}, {"ios_bundle_id", Value(s.ios_bundle_id)}, {"orientations", Value(std::move(orientations))},
                        {"drawable_scale", Value(static_cast<double>(s.drawable_scale))}});
    // written only when the project names it: the manifests of builds before the field stay byte for byte
    if (!s.ios_ar.empty()) out.set("ios_ar", Value(s.ios_ar));
    if (s.android_bundle) out.set("android_bundle", Value(true));
    if (s.android_asset_packs) out.set("android_asset_packs", Value(true));
    if (s.windows_10) out.set("windows_10", Value(true));
    const std::pair<std::string_view, const std::string*> names[] = {{"android_former_activity", &s.android_former_activity}, {"android_admin_receiver", &s.android_admin_receiver}, {"android_data_folder", &s.android_data_folder}};
    for (const auto& [key, name] : names)
        if (!name->empty()) out.set(key, Value(*name));
    if (s.suspend_save_seconds_set) out.set("suspend_save_seconds", Value(static_cast<double>(s.suspend_save_seconds)));
    // the same for the adaptive icon's layers: only a project that names one shows it
    const std::pair<std::string_view, const std::string*> layers[] = {{"android_icon_foreground", &s.android_icon_foreground}, {"android_icon_background", &s.android_icon_background},
                                                                       {"android_icon_monochrome", &s.android_icon_monochrome}};
    for (const auto& [key, layer] : layers)
        if (!layer->empty()) out.set(key, Value(*layer));
    if (std::string version_error; !check_apple_version(s.version, version_error)) out.set("apple_version_error", Value("for Apple builds: " + version_error));
    return out;
}

bool valid_apple_version(std::string_view version) noexcept {
    if (version.empty()) return false;
    int parts = 1;
    std::size_t digits = 0;
    for (const char c : version) {
        if (c == '.') {
            if (digits == 0 || ++parts > 3) return false;
            digits = 0;
        } else if (c >= '0' && c <= '9') {
            ++digits;
        } else {
            return false;
        }
    }
    return digits > 0;
}

bool check_apple_version(std::string_view version, std::string& error) {
    if (valid_apple_version(version)) return true;
    error = "player.version " + std::string(version) + " is not an Apple short version string: one to three non-negative integers separated by periods (for example 1.0 or 1.2.3)";
    return false;
}

std::span<const std::string_view> app_setting_fields() noexcept { return kFields; }

bool set_app_setting(Value& project_settings, std::string_view field, const Value& value, std::string& error) {
    if (std::find(std::begin(kFields), std::end(kFields), field) == std::end(kFields)) {
        error = "no application setting " + std::string(field) + ": the fields are";
        for (const std::string_view f : kFields) error += " " + std::string(f);
        return false;
    }
    const bool boolean = field == "android_kiosk" || field == "android_bundle" || field == "android_asset_packs" || field == "windows_10" || field == "android_test_only" || field == "keep_screen_on" || field == "android_fullscreen" || field == "android_edge_touches" || field == "speech" || field == "share" || field == "haptics";
    const bool list = field == "orientations" || field == "android_abis";
    const bool number = field == "drawable_scale" || field == "suspend_save_seconds";
    if (!value.is_null() && (number ? !value.is_number() : value.type() != (boolean ? Type::Bool : list ? Type::Array : Type::String))) {
        error = std::string(field) + (boolean ? " takes a boolean (jage edit: value=true)"
                                      : field == "android_abis" ? " takes a list of Android ABIs (jage edit: value='[\"arm64-v8a\",\"armeabi-v7a\"]')"
                                      : list ? " takes a list of orientations (jage edit: value='[\"landscape-left\"]')"
                                      : field == "suspend_save_seconds" ? " takes a number (jage edit: value=2.5)"
                                      : number ? " takes a number from 0.25 to 1 (jage edit: value=0.5)" : " takes a string (jage edit: value='\"1.0\"')");
        return false;
    }
    Value next = project_settings.type() == Type::Object ? project_settings : Value(Object{});
    if (const Value* p = next.find("player"); p == nullptr || p->type() != Type::Object) next.set("player", Value(Object{}));
    Value& player = *next.find("player");
    const bool remove = value.is_null() || (!boolean && !list && !number && value.as_string().empty());
    if (field.starts_with("usage.") || field.starts_with("ios.")) {
        const std::string group(field.substr(0, field.find('.'))), member(field.substr(field.find('.') + 1));
        if (const Value* u = player.find(group); u == nullptr || u->type() != Type::Object) player.set(group, Value(Object{}));
        Value& object = *player.find(group);
        if (remove) (void)object.erase(member);
        else object.set(member, value);
        if (object.as_object().empty()) (void)player.erase(group);
    } else if (remove) {
        (void)player.erase(field);
    } else {
        player.set(field, value);
    }
    AppSettings checked;
    if (!read_app_settings(next, "game", checked, error)) return false;
    project_settings = std::move(next);
    return true;
}

bool valid_bundle_identifier(std::string_view id) noexcept { return valid_identifier(id); }

std::string app_file_name(std::string_view name) {
    std::string out;
    for (const char c : name)
        if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f && std::string_view("/\\:<>\"|?*").find(c) == std::string_view::npos) out.push_back(c);
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    const std::size_t first = out.find_first_not_of(" .");
    out.erase(0, first == std::string::npos ? out.size() : first);
    if (out.size() > kLongestFileName) {
        std::size_t end = kLongestFileName;
        while (end > 0 && (static_cast<unsigned char>(out[end]) & 0xC0) == 0x80) --end;  // never inside a character
        out.resize(end);
        while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    }
    // Windows keeps these names for devices, with any extension and with a superscript 1, 2 or 3 as well
    const std::string stem = lower(std::string_view(out).substr(0, out.find('.')));
    const std::string_view number = std::string_view(stem).substr(std::min<std::size_t>(stem.size(), 3));
    const bool numbered = (stem.starts_with("com") || stem.starts_with("lpt")) &&
                          ((number.size() == 1 && number[0] >= '1' && number[0] <= '9') || number == "\xC2\xB9" || number == "\xC2\xB2" || number == "\xC2\xB3");
    if (numbered || stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") out.insert(stem.size(), "_");
    return out.empty() ? std::string("Game") : out;
}

std::string app_program_file(std::string_view name, std::string_view platform) {
    const std::string file = app_file_name(name);
    if (platform == "windows") return file + ".exe";
    return std::ranges::find(kLayoutNames, lower(file)) == std::end(kLayoutNames) ? file : file + ".bin";
}

bool app_icon_source_pngs(std::string_view project, std::string_view key, std::string_view noun, std::string_view path, std::uint32_t minimum, std::span<const std::uint32_t> sizes,
                          std::vector<assets::IconPng>& pngs, std::string& error) {
    pngs.clear();
    std::vector<std::uint8_t> bytes;
    const platform::ResolvedRoot root{std::string(project)};
    std::string full;
    if (!root.inside(path, full, error)) { error = std::string(key) + ": " + error; return false; }
    if (!platform::read_file(full, bytes)) { error = std::string(key) + " names " + std::string(path) + ", which does not read"; return false; }
    if (lower(platform::extension(path)) == ".svg") {
        assets::VectorDocument doc;
        std::string reason;
        if (!assets::parse_svg(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), doc, reason)) { error = std::string(key) + " " + std::string(path) + ": " + reason; return false; }
        for (const std::uint32_t size : sizes) pngs.push_back(assets::IconPng{size, assets::encode_png(assets::rasterize_vector(doc, size, size))});
        return true;
    }
    assets::Image image;
    std::string reason;
    if (!assets::decode_image(bytes, image, reason)) { error = std::string(key) + " " + std::string(path) + ": " + reason; return false; }
    if (image.format != assets::PixelFormat::RGBA8 || image.width != image.height || image.width < minimum) {
        error = std::string(key) + " " + std::string(path) + " is " + std::to_string(image.width) + " x " + std::to_string(image.height) + (image.format != assets::PixelFormat::RGBA8 ? " with more than 8 bits a channel" : "") +
                ": the " + std::string(noun) + " is a square 8-bit image of at least " + std::to_string(minimum) + " pixels, or an SVG";
        return false;
    }
    for (const std::uint32_t size : sizes) pngs.push_back(assets::IconPng{size, assets::encode_png(image.width == size ? image : scale_down(image, size))});
    return true;
}

bool valid_icon_colour(std::string_view text) noexcept {
    return text.size() == 7 && text[0] == '#' && std::all_of(text.begin() + 1, text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
}

bool app_icon_pngs(std::string_view project, const AppSettings& s, std::span<const std::uint32_t> sizes, std::vector<assets::IconPng>& pngs, std::string& error) {
    pngs.clear();
    if (s.icon.empty()) {
        // the engine's icon: its image of that size, else the next larger one scaled down
        for (const std::uint32_t size : sizes) {
            const platform::AppIconImage* from = nullptr;
            for (const platform::AppIconImage& i : platform::app_icon_images()) if (from == nullptr && i.size >= size) from = &i;
            if (from == nullptr) { error = "the engine's icon has no image of " + std::to_string(size) + " pixels or more"; return false; }
            if (from->size == size) { pngs.push_back(assets::IconPng{size, std::vector<std::uint8_t>(from->png.begin(), from->png.end())}); continue; }
            assets::Image image;
            std::string reason;
            if (!assets::decode_image(from->png, image, reason) || image.format != assets::PixelFormat::RGBA8) { error = "the engine's icon does not decode: " + reason; return false; }
            pngs.push_back(assets::IconPng{size, assets::encode_png(scale_down(image, size))});
        }
        return true;
    }
    return app_icon_source_pngs(project, "player.icon", "icon", s.icon, kIconSourceSize, sizes, pngs, error);
}

bool app_icon_icns(std::string_view project, const AppSettings& s, std::vector<std::uint8_t>& out, std::string& error) {
    std::vector<assets::IconPng> pngs;
    if (s.icon.empty()) {
        const auto icons = platform::app_icon_images();
        assets::Image mark;
        if (icons.empty() || !assets::decode_png(icons.back().png, mark, error) || mark.width != 1024 || mark.height != 1024 || mark.format != assets::PixelFormat::RGBA8) {
            error = "cannot load the engine's 1024 pixel icon";
            return false;
        }
        for (const auto size : kIcnsSizes) pngs.push_back({size, assets::encode_png(mac_icon(mark, size))});
    } else if (!app_icon_pngs(project, s, kIcnsSizes, pngs, error)) {
        return false;
    }
    out = assets::build_icns(pngs);
    if (out.empty()) { error = "the application icon did not build into an .icns"; return false; }
    return true;
}




std::string layout_directory(std::string_view build) {
    const std::string dir = platform::normalize(build);
    if (platform::exists(platform::join(dir, "manifest.json"))) return dir;
    for (const LayoutForm& f : layout_forms()) if (std::string at = f.direct(dir); !at.empty()) return at;
    for (const LayoutForm& f : layout_forms()) if (std::string at = f.search(dir); !at.empty()) return at;
    return dir;
}

bool installed_package_layout(std::string_view layout) {
    const platform::PackageRoots roots = platform::package_roots();
    return !roots.layout.empty() && !roots.libraries.empty() && platform::normalize(layout) == platform::normalize(roots.layout);
}

std::string listed_file_path(std::string_view layout, std::string_view listed) {
    for (const LayoutForm& f : layout_forms()) if (std::string at = f.package_file(layout, listed); !at.empty()) return at;
    return platform::join(layout, listed);
}

std::string player_layout_directory(std::string_view executable_directory) {
    if (const platform::PackageRoots roots = platform::package_roots(); !roots.layout.empty()) return platform::normalize(roots.layout);
    for (const LayoutForm& f : layout_forms()) if (std::string at = f.player_layout(executable_directory); !at.empty()) return at;
    return platform::normalize(executable_directory);
}

}  // namespace jage::build
