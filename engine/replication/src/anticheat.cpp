#include "jage/replication/anticheat.hpp"
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/replication/replication.hpp"
#include "jage/sim/sim.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::replication {
namespace {
using U32 = std::uint32_t;
using Id = std::uint64_t;
using core::fnv1a64;
using namespace core::json;
struct NullProvider final : AntiCheatProvider {
    ProviderInfo info() const override { return {"null", "1", true, true}; }
    bool begin_client(const AntiCheatHost& host, std::string_view, std::string&) override {
        host.local_state(host.self, Integrity::Unprotected, 0, {});
        return true;
    }
    void end_client() override {}
    bool begin_server(const AntiCheatHost&, std::string_view, std::string&) override { return true; }
    void end_server() override {}
    void register_peer(const PeerIdentity&) override {}
    void unregister_peer(U32) override {}
    void receive(U32, std::span<const std::byte>) override {}
    void tick(U32) override {}
    void forward(const Violation&) override {}
    void sanction(const PeerIdentity&, PeerAction, U32, std::string_view) override {}
};
struct Registry {
    NullProvider empty;
    std::map<Id, AntiCheatProvider*> providers{{fnv1a64("null"), &empty}};
    std::vector<Protection::Impl*> instances;
};
Registry& registry() { static auto* r = new Registry; return *r; }
struct Peer {
    ecs::Entity entity;
    net::TokenClaims claims;
    U32 joined;
    std::string address;
    std::map<Id, Integrity> states;
    bool refused = false;
    U32 messages = 0;
    PeerIdentity identity(U32 id, Id key) const {
        std::string_view subject;
        for (const auto& entry : claims.identities) if (entry.provider == key) subject = entry.subject.data();
        return {id, claims.account, claims.character, subject, address, (claims.flags & net::kClaimUnprotectedPlatform) != 0};
    }
};
struct Request {
    Id key;
    U32 id;
    PeerAction action;
    U32 reason;
    std::string text;
};
struct Binding {
    Protection::Impl* owner;
    AntiCheatProvider* provider;
    Id key;
    std::string profile;
    Integrity local = Integrity::Unknown;
    U32 reason = 0;
    std::string text;
    AntiCheatHost host{};
};
template<class T> void message(T& out, Id key, std::span<const std::byte> bytes) {
    out.provider = key;
    out.length = static_cast<U32>(bytes.size());
    if (!bytes.empty()) std::memcpy(out.bytes, bytes.data(), bytes.size());
}
}
struct Protection::Impl {
    ServerReplication* server = nullptr;
    ClientReplication* client = nullptr;
    std::map<Id, Binding> bindings;
    std::map<U32, Peer> peers;
    std::set<Id> required;
    U32 timeout = 60, messages = 0;
    Id ban_until = 0;
    Response failure = Response::Kick, threshold = Response::Correct;
    bool started = false;
    std::vector<Request> requests;

    U32 budget() const { return server ? server->config().max_events_per_tick : 256; }
    static bool send(void* ptr, U32 id, std::span<const std::byte> bytes) {
        auto& b = *static_cast<Binding*>(ptr);
        auto& x = *b.owner;
        if (bytes.size() > kMaxProviderMessage) return false;
        if (x.client && !id) {
            if (x.messages >= x.budget()) return false;
            ++x.messages;
            AntiCheatClientMessage m;
            message(m, b.key, bytes);
            return x.client->send(m);
        }
        if (x.server && x.peers.contains(id)) {
            auto& peer = x.peers.at(id);
            if (peer.messages >= x.budget()) return false;
            ++peer.messages;
            AntiCheatServerMessage m;
            message(m, b.key, bytes);
            return x.server->send(m, peer.entity);
        }
        return false;
    }
    static void local(void* ptr, Integrity value, U32 reason, std::string_view text) {
        auto& b = *static_cast<Binding*>(ptr);
        b.local = value;
        b.reason = reason;
        b.text = text.substr(0, 512);
    }
    static void state(void* ptr, U32 id, Integrity value) {
        auto& b = *static_cast<Binding*>(ptr);
        auto& entries = b.owner->peers;
        if (auto it = entries.find(id); it != entries.end()) it->second.states[b.key] = value;
    }
    static void action(void* ptr, U32 id, PeerAction what, U32 reason, std::string_view text) {
        auto& b = *static_cast<Binding*>(ptr);
        auto& x = *b.owner;
        if (what != PeerAction::None && x.peers.contains(id) && x.requests.size() < x.budget())
            x.requests.push_back({b.key, id, what, reason, std::string(text.substr(0, 255))});
    }
    void attach(Id key, AntiCheatProvider& p) {
        const auto info = p.info();
        if (!started || (server ? !info.server : !info.client) || bindings.contains(key)) return;
        auto& b = bindings[key];
        b.owner = this;
        b.key = key;
        b.profile = "authority.provider." + std::string(info.name);
        b.provider = &p;
        b.host = {&b, send, local, state, action};
        std::string error;
        if (!(server ? p.begin_server(b.host, server->config().server_name, error) : p.begin_client(b.host, {}, error))) {
            core::emit(core::Severity::Error, "replication", "anti-cheat provider " + std::string(info.name) + ": " + error);
            bindings.erase(key);
            return;
        }
        for (auto& [id, peer] : peers) p.register_peer(peer.identity(id, key));
    }
    void detach(Id key) {
        auto it = bindings.find(key);
        if (it == bindings.end()) return;
        auto& p = *it->second.provider;
        for (auto& [id, peer] : peers) {
            p.unregister_peer(id);
            peer.states.erase(key);
        }
        p.end_host(it->second.host, server != nullptr);
        bindings.erase(it);
    }
};
bool register_provider(AntiCheatProvider& p) {
    const auto name = p.info().name;
    const Id key = fnv1a64(name);
    if (name.empty() || name.size() > 96 || !registry().providers.emplace(key, &p).second) return false;
    for (auto* i : registry().instances) i->attach(key, p);
    return true;
}
void unregister_provider(AntiCheatProvider& p) {
    const Id key = fnv1a64(p.info().name);
    auto& r = registry();
    if (!r.providers.contains(key) || r.providers.at(key) != &p) return;
    for (auto* i : r.instances) i->detach(key);
    r.providers.erase(key);
}
Protection::Protection(ServerReplication* s, ClientReplication* c) : impl_(std::make_unique<Impl>()) {
    impl_->server = s;
    impl_->client = c;
    registry().instances.push_back(impl_.get());
}
Protection::~Protection() {
    stop();
    std::erase(registry().instances, impl_.get());
}
void Protection::start() {
    if (impl_->started) return;
    impl_->started = true;
    for (auto [key, p] : registry().providers) impl_->attach(key, *p);
}
void Protection::stop() {
    while (!impl_->bindings.empty()) impl_->detach(impl_->bindings.begin()->first);
    impl_->peers.clear();
    impl_->requests.clear();
    impl_->started = false;
}
bool Protection::configure(std::string_view policy, std::string& error) {
    Value root;
    ParseError pe;
    if (!parse(policy, root, pe)) return false;
    const Value* providers = root.find("providers");
    std::set<Id> required;
    U32 timeout = 60;
    Response failure = Response::Kick, threshold = Response::Correct;
    if (providers) {
        for (const auto& [key, v] : providers->as_object()) {
            error = "invalid providers." + key;
            if (key == "require" && v.type() == Type::Array) {
                for (const auto& name : v.as_array()) {
                    auto id = fnv1a64(name.as_string());
                    if (name.as_string() == "null" || !impl_->bindings.contains(id)) {
                        error = "required anti-cheat provider unavailable: " + name.as_string();
                        return false;
                    }
                    required.insert(id);
                }
            } else if (key == "timeout_seconds" && v.type() == Type::Int && v.as_uint() && v.as_uint() <= 3600) timeout = static_cast<U32>(v.as_uint());
            else if (key == "forward" || key == "on_failure") {
                bool found = false;
                for (auto r : {Response::Log, Response::Correct, Response::Drop, Response::Kick, Response::BanTemporary}) {
                    if (v.as_string() != response_name(r)) continue;
                    (key == "forward" ? threshold : failure) = r;
                    found = true;
                }
                if (!found) return false;
            } else return false;
        }
    }
    impl_->required = std::move(required);
    impl_->timeout = timeout;
    impl_->threshold = threshold;
    impl_->failure = failure;
    return true;
}
void Protection::join(ecs::Entity c, U32 id, const net::TokenClaims& claims) {
    auto& x = *impl_;
    auto& peer = x.peers[id];
    peer.entity = c;
    peer.claims = claims;
    peer.joined = x.server->tick().value;
    peer.address = net::to_string(x.server->remote_address(c));
    for (auto& [key, b] : x.bindings) b.provider->register_peer(peer.identity(id, key));
}
void Protection::leave(U32 id) {
    if (!impl_->peers.erase(id)) return;
    for (auto& [key, b] : impl_->bindings) b.provider->unregister_peer(id);
}
bool Protection::ready(U32 id) const {
    auto& x = *impl_;
    if (!x.peers.contains(id)) return false;
    const auto& p = x.peers.at(id);
    if (p.refused) return false;
    if (p.claims.flags & (net::kClaimUnprotectedPlatform | net::kClaimOperatorExemption)) return true;
    for (auto key : x.required) if (!p.states.contains(key) || p.states.at(key) != Integrity::Protected) return false;
    return true;
}
void Protection::receive(U32 id, Id provider, const std::uint8_t* bytes, U32 n) {
    auto& x = *impl_;
    if (n > kMaxProviderMessage || !x.bindings.contains(provider) || (!x.client && !x.peers.contains(id))) return;
    auto& b = x.bindings.at(provider);
    b.provider->receive_from(b.host, id, std::as_bytes(std::span(bytes, n)));
}
void Protection::tick(U32 tick) {
    auto& x = *impl_;
    x.messages = 0;
    for (auto& [id, peer] : x.peers) peer.messages = 0;
    for (const auto& [key, b] : x.bindings) {
        JAGE_PROFILE_ZONE(b.profile, "net");
        b.provider->tick(tick);
    }
    if (!x.server) return;
    auto& a = x.server->authority();
    for (auto& [id, peer] : x.peers) {
        if (peer.refused || ready(id)) continue;
        for (auto key : x.required) {
            const auto state = peer.states[key];
            if (state == Integrity::Protected) continue;
            const bool timeout = tick - peer.joined >= x.timeout * x.server->simulation().clock().base_hz;
            if (state == Integrity::Unknown && !timeout && x.bindings.contains(key)) continue;
            const U32 code = state == Integrity::Unprotected ? 4u : 5u;
            const auto name = "provider." + std::string(x.bindings.contains(key) ? x.bindings.at(key).provider->info().name : "missing") + ".admission";
            a.report(peer.entity, a.declare(name, CheckKind::Provider), int(state), int(Integrity::Protected), code, x.failure,
                     code == 4 ? "Protection required" : "Protection verification failed");
            peer.refused = true;
            break;
        }
    }
    for (const auto& r : x.requests) {
        if (!x.peers.contains(r.id) || !x.bindings.contains(r.key)) continue;
        const auto name = "provider." + std::string(x.bindings.at(r.key).provider->info().name) + "." + std::to_string(r.reason);
        a.report(x.peers.at(r.id).entity, a.declare(name, CheckKind::Provider), int(r.action), 0, r.reason,
                 r.action == PeerAction::BanTemporary ? Response::BanTemporary : Response::Kick, r.text);
    }
    x.requests.clear();
}
void Protection::set_ban_until(Id until) { impl_->ban_until = until; }
void Protection::forward(std::span<const Violation> stream) {
    auto& x = *impl_;
    for (const auto& v : stream) {
        const auto it = x.peers.find(v.connection);
        const bool admission = v.kind == CheckKind::Provider && v.name.ends_with(".admission");
        if (it != x.peers.end() && (admission || v.response >= Response::Kick)) {
            auto& w = x.server->world();
            const auto c = it->second.entity;
            if (w.alive(c) && !w.has<NetDisconnectRequest>(c)) {
                AuthorityNotice n;
                n.check = v.check;
                n.code = admission ? static_cast<U32>(v.detail) : v.response == Response::BanTemporary && v.account ? 2u : 1u;
                if (n.code == 2) n.until = x.ban_until;
                const std::string_view msg = v.text.empty() ? std::string_view(v.name) : std::string_view(v.text);
                std::memcpy(n.text, msg.data(), std::min(msg.size(), sizeof n.text - 1));
                x.server->send(n, c);
                x.server->drop_held(c);
                w.add(c, ecs::type_id<NetDisconnectRequest>());
                core::emit(core::Severity::Info, "replication", "connection " + std::to_string(v.connection) + " is closed by the check " + std::string(v.name) + (v.text.empty() ? "" : ": " + std::string(v.text)));
            }
        }
        for (auto& [key, b] : x.bindings) {
            if (v.response >= x.threshold || v.kind == CheckKind::Report) b.provider->forward(v);
            if (v.response == Response::BanTemporary && v.account && it != x.peers.end())
                b.provider->sanction(it->second.identity(v.connection, key), PeerAction::BanTemporary, x.server->authority().ban_seconds(), v.name);
        }
    }
}
std::string Protection::snapshot() const {
    Array list;
    for (const auto& [key, b] : impl_->bindings) {
        const auto info = b.provider->info();
        Object states;
        for (const auto& [id, p] : impl_->peers) if (p.states.contains(key)) states.emplace_back(std::to_string(id), int(p.states.at(key)));
        list.emplace_back(Object{{"name", info.name}, {"version", info.version}, {"state", int(b.local)}, {"reason", Id(b.reason)}, {"text", b.text}, {"peers", std::move(states)}});
    }
    return write_line(list);
}
}
using jage::replication::AntiCheatClientMessage;
using jage::replication::AntiCheatServerMessage;
using jage::replication::AuthorityNotice;
JAGE_EVENT_IMPL(AntiCheatClientMessage, 1) {
    b.route(jage::schema::EventRoute::ClientToServer);
    b.admission();
    JAGE_FIELD(provider);
    JAGE_FIELD(length).range(0, 1024);
    JAGE_FIELD(bytes);
}
JAGE_EVENT_IMPL(AntiCheatServerMessage, 1) {
    b.route(jage::schema::EventRoute::ServerToOwner);
    JAGE_FIELD(provider);
    JAGE_FIELD(length).range(0, 1024);
    JAGE_FIELD(bytes);
}
JAGE_EVENT_IMPL(AuthorityNotice, 1) {
    b.route(jage::schema::EventRoute::ServerToOwner);
    JAGE_FIELD(code);
    JAGE_FIELD(until);
    JAGE_FIELD(check);
    JAGE_FIELD(text);
}
JAGE_FP_STRICT_END
