#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/persist/hosted_server.hpp"
#include "jage/persist/hosted_world.hpp"
#include "jage/persist/kv.hpp"
#include "jage/replication/replication.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// What a hosted server session runs (manual 33, "Hosted server"): the open server, or a provider its settings name.
namespace jage::persist {

struct HostingProvider {
    std::string_view name;
    std::span<const std::string_view> keys;  // the settings it understands beside the open ones
    bool (*attach)(replication::Session& server, const core::json::Value& settings, std::string& error) = nullptr;
    bool (*check)(const core::json::Value& settings, std::string& error) = nullptr;  // what attach refuses from the settings alone, asked before the server listens
};
extern core::Registry<HostingProvider> hosting_provider_registry;
#define JAGE_HOSTING_PROVIDER(...) JAGE_REGISTER(::jage::persist::hosting_provider_registry, ::jage::persist::HostingProvider{__VA_ARGS__})

// The settings are a JSON object; `provider` names who runs the server, the open one without it. A key nobody chosen knows is refused.
[[nodiscard]] bool check_hosted(const core::json::Value& settings, std::string& error);
[[nodiscard]] bool attach_hosted(replication::Session& server, const core::json::Value& settings, std::string& error);

// The open server: its world, its players and, with `save`, the store the game saves the world to.
struct OpenServerConfig {
    std::string name;
    HostedWorldConfig world;  // `world` empty: it streams none; `cache` empty: `content` in the save store's folder, without a store the user's cache folder
    HostedServerConfig server;
    replication::HeldLimits held;
    std::shared_ptr<KvStore> save;  // stays open until the server's world ends
    [[nodiscard]] static bool from_json(const core::json::Value& settings, OpenServerConfig& out, std::string& error);
};
[[nodiscard]] HostedServer* attach_open_server(replication::Session& server, OpenServerConfig config, std::string& error);

}  // namespace jage::persist

JAGE_FP_STRICT_END
