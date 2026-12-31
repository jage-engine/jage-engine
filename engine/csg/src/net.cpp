// Server-authoritative replication of CsgBody operations (manual 34, "Networked games"): the operation log travels, not the mesh.
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "jage/core/diagnostics.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/net.hpp"
#include "jage/replication/components.hpp"
#include "jage/replication/session.hpp"

namespace jage::csg {
namespace {

// sessions named by install_net (in-process hosts); registered sessions are found through the replication registry
struct NetEntry {
    replication::Session* session = nullptr;
    std::uint64_t token = 0;  // the install that named it: an older handle's end leaves a later one's name alone
};
// never destroyed: a World that outlives the statics of this file still calls forget_net from its destructor
struct NetSessions {
    std::mutex mutex;
    std::map<const ecs::World*, NetEntry> map;
    std::uint64_t installs = 0;
};
NetSessions& net_sessions() {
    static NetSessions* s = new NetSessions;
    return *s;
}

// a world destroyed with its name still held: nothing may find the session through its address
void forget_net(ecs::World& w) {
    NetSessions& all = net_sessions();
    const std::lock_guard<std::mutex> lock(all.mutex);
    all.map.erase(&w);
}

replication::Session* session_for(const ecs::World& w) {
    {
        NetSessions& all = net_sessions();
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.map.find(&w);
        if (it != all.map.end()) return it->second.session;
    }
    return replication::session_of(w);
}

struct NetState {
    std::map<std::uint64_t, std::map<std::int32_t, std::uint32_t>> sent;  // connection entity -> ghost -> last sequence sent
    std::map<std::int32_t, std::map<std::uint32_t, CsgNetOperation>> held; // client: operations of ghosts not here yet
    const replication::ClientReplication* held_client = nullptr;
    std::int32_t held_connection_id = 0;
};

// Server: every connection gets every body's log from where it stands, so a late joiner starts at the first operation.
void server_send(ecs::World& w, const sim::Tick&, void* user) {
    replication::Session* session = session_for(w);
    if (session == nullptr || session->server() == nullptr) return;
    auto& st = *static_cast<NetState*>(user);
    replication::ServerReplication& server = *session->server();
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<CsgBody>(), ecs::type_id<replication::NetGhost>()}, {}, {}, {}, false});
    std::vector<std::pair<std::int32_t, ecs::Entity>> bodies;
    for (ecs::ChunkView& v : q.chunks()) {
        const auto ghosts = v.get_read<replication::NetGhost>();
        for (std::uint32_t r = 0; r < v.count; ++r) bodies.push_back({ghosts[r].id, v.entities()[r]});
    }
    const std::vector<ecs::Entity> connections = server.connections();
    for (auto it = st.sent.begin(); it != st.sent.end();) {
        const bool here = std::any_of(connections.begin(), connections.end(), [&](ecs::Entity c) { return c.id() == it->first; });
        it = here ? std::next(it) : st.sent.erase(it);
    }
    for (const ecs::Entity connection : connections) {
        if (!w.has<replication::NetInGame>(connection)) continue;
        std::map<std::int32_t, std::uint32_t>& sent = st.sent[connection.id()];
        for (const auto& [ghost, body] : bodies) {
            std::uint32_t& last = sent[ghost];
            for (const CsgOperation& o : operations_after(w, body, last)) {
                const CsgNetOperation n{ghost, o.sequence, o.op, o.shape, o.pose};
                if (!server.send(n, connection)) break;
                last = o.sequence;
            }
        }
    }
}

// Client: operations apply to their ghost in sequence; those of a ghost that has not arrived wait for it.
void client_receive(ecs::World& w, const sim::Tick&, void* user) {
    auto& st = *static_cast<NetState*>(user);
    replication::Session* session = session_for(w);
    replication::ClientReplication* const cl = session != nullptr ? session->client() : nullptr;
    const std::int32_t conn_id = cl != nullptr ? cl->connection_id() : 0;
    // held operations belong to one connection: a close, a welcome or another link drops them
    bool other_link = cl != st.held_client || conn_id != st.held_connection_id;
    if (cl != nullptr)
        for (const replication::NetConnectionEvent& ev : cl->connection_events())
            other_link = other_link || ev.state == replication::NetLinkState::Disconnected || ev.state == replication::NetLinkState::Connected;
    if (other_link) st.held.clear();
    st.held_client = cl;
    st.held_connection_id = conn_id;
    if (cl == nullptr) return;
    replication::ClientReplication& client = *cl;
    const ecs::Entity conn = client.connection();
    const replication::NetConnection* nc = w.alive(conn) ? w.get_read<replication::NetConnection>(conn) : nullptr;
    if (conn_id == 0 || nc == nullptr || nc->state != replication::NetLinkState::Connected) return;
    const std::uint64_t type = schema::type_hash_of<CsgNetOperation>();
    for (const replication::ReceivedEvent& e : client.received()) {
        if (e.earlier_connection || e.type != type || e.value.size() != sizeof(CsgNetOperation)) continue;
        CsgNetOperation n{};
        std::memcpy(&n, e.value.data(), sizeof n);
        st.held[n.ghost][n.sequence] = n;
    }
    for (auto it = st.held.begin(); it != st.held.end();) {
        const ecs::Entity body = client.ghost_entity(it->first);
        if (!w.alive(body) || !w.has<CsgBody>(body)) { ++it; continue; }
        for (const auto& [seq, n] : it->second) (void)apply_operation(w, body, CsgOperation{schema::EntityRef{body.id()}, n.sequence, n.op, n.shape, n.pose});
        it = st.held.erase(it);
    }
}

// every Simulation gets both systems; they act when the world belongs to a networked session
std::shared_ptr<void> attach_net(sim::Simulation& simulation) {
    auto state = std::make_shared<NetState>();
    std::string error;
    sim::System send = sim::declared("csg.net-send");
    send.main = &server_send;
    send.user = state.get();
    sim::System receive = sim::declared("csg.net-receive");
    receive.main = &client_receive;
    receive.user = state.get();
    if (simulation.add(std::move(send), &error) == sim::kNoSystem || simulation.add(std::move(receive), &error) == sim::kNoSystem) {
        core::emit(core::Severity::Error, "csg", "csg.net: " + error);
        return nullptr;
    }
    return state;
}

}  // namespace

std::shared_ptr<void> install_net(replication::Session& session) {
    const ecs::World* w = &session.world();
    std::uint64_t token = 0;
    {
        NetSessions& all = net_sessions();
        const std::lock_guard<std::mutex> lock(all.mutex);
        token = ++all.installs;
        all.map[w] = NetEntry{&session, token};
    }
    return std::shared_ptr<void>(new int(0), [w, token](int* p) {
        NetSessions& all = net_sessions();
        {
            const std::lock_guard<std::mutex> lock(all.mutex);
            const auto it = all.map.find(w);
            if (it != all.map.end() && it->second.token == token) all.map.erase(it);
        }
        delete p;
    });
}

bool net_installed(const ecs::World* world) noexcept {
    NetSessions& all = net_sessions();
    const std::lock_guard<std::mutex> lock(all.mutex);
    return all.map.contains(world);
}

}  // namespace jage::csg

static const jage::schema::Registration jage_csg_net_registration{[] {
    jage::sim::register_world_systems(&jage::csg::attach_net);
    jage::ecs::on_world_destroy(&jage::csg::forget_net);
}};

JAGE_SYSTEM("csg.net-send", "csg") {
    s.group(jage::schema::SystemGroup::LateSimulation).reads<jage::csg::CsgBody>().doc("a server sends every CsgBody operation to every connection in game, from where the connection stands");
}
JAGE_SYSTEM("csg.net-receive", "csg") {
    s.group(jage::schema::SystemGroup::Simulation).order(-1000).writes<jage::csg::CsgBody>().doc("a client applies the server's CsgBody operations to their ghosts in sequence");
}
