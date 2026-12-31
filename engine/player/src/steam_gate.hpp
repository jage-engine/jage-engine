#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/platform/library.hpp"

namespace jage::player::detail {

struct SteamGateInput {
    std::uint32_t configured_app_id = 0;
    bool development = false;
    bool server = false;
    bool shader_census = false;
    bool window = true;
    std::string platform;
    std::string executable_dir;
    std::string layout_dir;
    std::string working_dir;
    std::vector<std::pair<std::string, std::string>> native_libraries;
    std::function<bool(std::string_view, std::string&)> get_env;
};

class SteamGateSession {
public:
    SteamGateSession() = default;
    ~SteamGateSession() { shutdown(); }
    SteamGateSession(const SteamGateSession&) = delete;
    SteamGateSession& operator=(const SteamGateSession&) = delete;
    SteamGateSession(SteamGateSession&& o) noexcept : lib_(std::move(o.lib_)), shutdown_fn_(o.shutdown_fn_) { o.shutdown_fn_ = nullptr; }
    SteamGateSession& operator=(SteamGateSession&& o) noexcept {
        if (this != &o) { shutdown(); lib_ = std::move(o.lib_); shutdown_fn_ = o.shutdown_fn_; o.shutdown_fn_ = nullptr; }
        return *this;
    }

    void adopt(platform::Library lib, void (*shutdown_fn)()) noexcept {
        shutdown();
        lib_ = std::move(lib);
        shutdown_fn_ = shutdown_fn;
    }

    void shutdown() noexcept {
        if (shutdown_fn_ != nullptr) {
            shutdown_fn_();
            shutdown_fn_ = nullptr;
        }
        lib_.close();
    }

    [[nodiscard]] bool active() const noexcept { return lib_.loaded(); }
    // Steam starts the game again: this process ends without an error.
    bool handed_over = false;

private:
    platform::Library lib_;
    void (*shutdown_fn_)() = nullptr;
};

// Checks environment variables and steam_appid.txt before window creation; refuses Spacewar (480) and mismatches in release builds.
[[nodiscard]] bool check_steam_app_id_environment(const SteamGateInput& in, std::string& error);

// Opens the verified steam_api library: a release build started outside Steam hands over to it, every other start initialises it and checks the app id.
[[nodiscard]] bool check_steam_client_init(const SteamGateInput& in, SteamGateSession& session, std::string& error);

}  // namespace jage::player::detail
