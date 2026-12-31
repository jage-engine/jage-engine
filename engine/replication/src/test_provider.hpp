#pragma once
#include "jage/replication/anticheat.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::replication {
struct ScriptedProvider final : AntiCheatProvider {
    std::string name = "test";
    Integrity script = Integrity::Protected;
    AntiCheatHost client{}, server{};
    std::uint32_t connected = 0, replies = 0, forwards = 0, sanctions = 0, ended = 0;
    ProviderInfo info() const override { return {name, "1", true, true}; }
    bool begin_client(const AntiCheatHost& host, std::string_view, std::string&) override {
        client = host;
        client.local_state(client.self, script, 0, "test");
        return true;
    }
    void end_client() override { client = {}; }
    bool begin_server(const AntiCheatHost& host, std::string_view, std::string&) override { server = host; return true; }
    void end_server() override { server = {}; ++ended; }
    void register_peer(const PeerIdentity& peer) override {
        connected = peer.connection;
        const std::byte challenge[]{std::byte{19}};
        server.send(server.self, connected, challenge);
    }
    void unregister_peer(std::uint32_t id) override { if (connected == id) connected = 0; }
    void receive(std::uint32_t id, std::span<const std::byte> bytes) override {
        receive_from(id ? server : client, id, bytes);
    }
    void receive_from(const AntiCheatHost& host, std::uint32_t id, std::span<const std::byte> bytes) override {
        if (bytes.size() != 1) return;
        if (!id && bytes.front() == std::byte{19} && script != Integrity::Unknown) {
            const std::byte answer[]{static_cast<std::byte>(script)};
            host.send(host.self, 0, answer);
        } else if (id && bytes.front() <= static_cast<std::byte>(Integrity::Violated)) {
            ++replies;
            host.peer_state(host.self, id, static_cast<Integrity>(bytes.front()));
        }
    }
    void violate(PeerAction action) { server.peer_action(server.self, connected, action, 71, "test violation"); }
    void tick(std::uint32_t) override {}
    void forward(const Violation&) override { ++forwards; }
    void sanction(const PeerIdentity&, PeerAction, std::uint32_t, std::string_view) override { ++sanctions; }
};
}
JAGE_FP_STRICT_END
