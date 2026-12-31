// Steam application id enforcement for built clients (manual 28, "Steam app id").
#include "steam_gate.hpp"

#include <algorithm>
#include <charconv>
#include <string>

#include "jage/platform/adapter.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::player::detail {
namespace {

std::string_view trim_ascii(std::string_view s) {
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; };
    while (!s.empty() && is_space(s.front())) s.remove_prefix(1);
    while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
    return s;
}

std::string_view first_token(std::string_view s) {
    s = trim_ascii(s);
    const std::size_t end = s.find_first_of(" \t\r\n\f\v");
    return end == std::string_view::npos ? s : s.substr(0, end);
}

bool parse_u32(std::string_view text, std::uint32_t& out) noexcept {
    if (text.empty()) return false;
    std::uint64_t v = 0;
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc() || p != text.data() + text.size() || v == 0 || v > 0xFFFFFFFFull) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool read_env(const SteamGateInput& in, std::string_view name, std::string& value) {
    return in.get_env ? in.get_env(name, value) : platform::get_env(name, value);
}

std::string init_result_name(int code) {
    switch (code) {
        case 1: return "FailedGeneric";
        case 2: return "NoSteamClient";
        case 3: return "VersionMismatch";
        default: return "code " + std::to_string(code);
    }
}

bool gate_applies(const SteamGateInput& in) noexcept {
    if (in.configured_app_id == 0) return false;
    const std::string_view plat = in.platform.empty() ? platform::platform_name(platform::adapter().platform) : std::string_view(in.platform);
    return build::steam_gate_applies(plat, in.server);
}

}  // namespace

bool check_steam_app_id_environment(const SteamGateInput& in, std::string& error) {
    if (!gate_applies(in)) return true;
    if (in.development) return true;
    const std::string configured = std::to_string(in.configured_app_id);
    if (in.configured_app_id == build::kSteamSpacewarAppId) {
        error = "player.steam_app_id is 480 (the Spacewar test id), which a release build refuses";
        return false;
    }
    for (const std::string_view var : {"SteamAppId", "SteamGameId"}) {
        std::string raw;
        if (!read_env(in, var, raw)) continue;
        const std::string_view trimmed = trim_ascii(raw);
        if (trimmed.empty()) continue;
        std::uint32_t parsed = 0;
        if (parse_u32(trimmed, parsed) && parsed == build::kSteamSpacewarAppId) {
            error = std::string(var) + "=480 (the Spacewar test app id) is refused in a release build (configured player.steam_app_id is " + configured + ")";
            return false;
        }
        if (parsed != in.configured_app_id) {
            error = std::string(var) + "=" + std::string(trimmed) + " does not match the project's configured player.steam_app_id (" + configured + ")";
            return false;
        }
    }
    std::vector<std::string> dirs;
    for (const std::string& d : {in.executable_dir, in.layout_dir, in.working_dir}) {
        if (d.empty()) continue;
        const std::string norm = platform::normalize(d);
        if (std::find(dirs.begin(), dirs.end(), norm) == dirs.end()) dirs.push_back(norm);
    }
    for (const std::string& d : dirs) {
        const std::string file = platform::join(d, "steam_appid.txt");
        std::string text;
        if (!platform::exists(file) || !platform::read_text(file, text)) continue;
        const std::string_view token = first_token(text);
        std::uint32_t parsed = 0;
        if (parse_u32(token, parsed) && parsed == build::kSteamSpacewarAppId) {
            error = "steam_appid.txt sets SteamAppId=480 (the Spacewar test app id), which is refused in a release build (configured player.steam_app_id is " + configured + ")";
            return false;
        }
        if (parsed != in.configured_app_id) {
            error = "steam_appid.txt sets app id " + std::string(token) + ", which does not match the project's configured player.steam_app_id (" + configured + ")";
            return false;
        }
    }
    return true;
}

bool check_steam_client_init(const SteamGateInput& in, SteamGateSession& session, std::string& error) {
    if (!gate_applies(in)) return true;
    if (in.shader_census && !in.window) return true;
    const std::string configured = std::to_string(in.configured_app_id);
    std::string lib_file, lib_path;
    for (const auto& [name, path] : in.native_libraries) {
        if (build::is_steam_api_library(name)) {
            lib_file = name;
            lib_path = path;
            break;
        }
    }
    if (lib_path.empty()) {
        error = "Steam is absent: player.steam_app_id is " + configured + ", but no steam_api native library is listed in player.native_libraries for this platform";
        return false;
    }
    platform::Library lib;
    std::string why;
    if (!lib.open(lib_path, why)) {
        error = "Steam is absent: cannot open verified native library " + lib_file + ": " + why;
        return false;
    }
    // Asked before the first call into Steam. False for a start by Steam and with a steam_appid.txt.
    if (const auto restart = reinterpret_cast<bool (*)(std::uint32_t)>(lib.symbol("SteamAPI_RestartAppIfNecessary")); !in.development && restart != nullptr && restart(in.configured_app_id)) {
        session.handed_over = true;
        return false;
    }
    using InitFlatFn = int (*)(char*);
    using InitLegacyFn = bool (*)();
    using ShutdownFn = void (*)();
    using UtilsFn = void* (*)();
    using GetAppIdFn = std::uint32_t (*)(void*);
    const auto init_flat = reinterpret_cast<InitFlatFn>(lib.symbol("SteamAPI_InitFlat"));
    const auto init_legacy = reinterpret_cast<InitLegacyFn>(lib.symbol("SteamAPI_Init"));
    const auto shutdown_fn = reinterpret_cast<ShutdownFn>(lib.symbol("SteamAPI_Shutdown"));
    if (init_flat != nullptr) {
        char err_buf[1024] = {};
        const int rc = init_flat(err_buf);
        err_buf[sizeof(err_buf) - 1] = '\0';
        if (rc != 0) {
            const std::string_view msg = trim_ascii(err_buf);
            error = "Steam is absent: SteamAPI_Init failed for app id " + configured + " (" + init_result_name(rc) + (msg.empty() ? std::string(")") : ": " + std::string(msg) + ")");
            return false;
        }
    } else if (init_legacy != nullptr) {
        if (!init_legacy()) {
            error = "Steam is absent: SteamAPI_Init failed for app id " + configured;
            return false;
        }
    } else {
        error = "Steam is absent: " + lib_file + " exports neither SteamAPI_InitFlat nor SteamAPI_Init";
        return false;
    }
    if (!in.development) {
        auto utils_fn = reinterpret_cast<UtilsFn>(lib.symbol("SteamAPI_SteamUtils_v010"));
        if (utils_fn == nullptr) utils_fn = reinterpret_cast<UtilsFn>(lib.symbol("SteamAPI_SteamUtils_v011"));
        const auto get_app_id = reinterpret_cast<GetAppIdFn>(lib.symbol("SteamAPI_ISteamUtils_GetAppID"));
        void* utils = utils_fn != nullptr ? utils_fn() : nullptr;
        const std::uint32_t live = (utils != nullptr && get_app_id != nullptr) ? get_app_id(utils) : 0u;
        if (live == build::kSteamSpacewarAppId) {
            if (shutdown_fn != nullptr) shutdown_fn();
            error = "SteamAppId=480 (the Spacewar test app id) is refused in a release build (configured player.steam_app_id is " + configured + ")";
            return false;
        }
        if (live == 0) {
            if (shutdown_fn != nullptr) shutdown_fn();
            error = "Steam's app id cannot be read for configured player.steam_app_id (" + configured + ")";
            if (utils_fn == nullptr) error += ": " + lib_file + " exports neither SteamAPI_SteamUtils_v010 nor SteamAPI_SteamUtils_v011, the versions this player reads";
            else if (get_app_id == nullptr) error += ": " + lib_file + " exports no SteamAPI_ISteamUtils_GetAppID";
            return false;
        }
        if (live != in.configured_app_id) {
            if (shutdown_fn != nullptr) shutdown_fn();
            error = "Steam reported app id " + std::to_string(live) + ", which does not match the project's configured player.steam_app_id (" + configured + ")";
            return false;
        }
    }
    session.adopt(std::move(lib), shutdown_fn);
    return true;
}

}  // namespace jage::player::detail
