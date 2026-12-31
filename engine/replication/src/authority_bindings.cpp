#include "jage/replication/anticheat.hpp"
#include <cstring>
#include <map>
#include "jage/core/json.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::replication {
namespace {
using U32 = std::uint32_t;
using Id = std::uint64_t;
using Byte = std::uint8_t;
using namespace core::json;
using ecs::Entity;
Authority* authority(JageWorld* w) {
    auto* server = w ? server_of(scripting::world_of(w)) : nullptr;
    return server ? &server->authority() : nullptr;
}
U32 copy(std::string_view s, char* out, U32 capacity) {
    if (out && capacity >= s.size()) std::memcpy(out, s.data(), s.size());
    return static_cast<U32>(s.size());
}
struct ScriptCheck { JageCheckFn fn; void* user; };
using CheckKey = std::tuple<Id, Id, Id>;
std::map<CheckKey, ScriptCheck>& handlers() {
    static std::map<CheckKey, ScriptCheck> table;
    return table;
}
bool invoke(void* user, const CheckContext& ctx, std::span<const std::byte> bytes, CheckResult& result) {
    const auto h = *static_cast<ScriptCheck*>(user);
    const Id ids[]{ctx.connection.id(), ctx.sender.id(), ctx.tick.value, ctx.view_tick.value};
    double out[2]{};
    auto context = ctx;
    const auto ok = jage::scripting::managed_call(h.fn, h.user, &context, ids, bytes.data(), static_cast<U32>(bytes.size()), out);
    result = {out[0], out[1], ok < 0};
    return ok > 0;
}
struct Managed final : AntiCheatProvider {
    std::string name, version;
    U32 roles = 0;
    JageProviderFn fn = nullptr;
    void* user = nullptr;
    std::int32_t call(U32 op, U32 id = 0, std::string_view bytes = {}, const AntiCheatHost* host = nullptr) const {
        return jage::scripting::managed_call(fn, user, op, const_cast<AntiCheatHost*>(host), id, reinterpret_cast<const Byte*>(bytes.data()), static_cast<U32>(bytes.size()));
    }
    ProviderInfo info() const override { return {name, version, (roles & 1) != 0, (roles & 2) != 0}; }
    bool begin_client(const AntiCheatHost& host, std::string_view s, std::string&) override { return call(1, 0, s, &host) > 0; }
    void end_client() override { call(2); }
    bool begin_server(const AntiCheatHost& host, std::string_view s, std::string&) override { return call(3, 0, s, &host) > 0; }
    void end_server() override { call(4); }
    void register_peer(const PeerIdentity& p) override {
        call(5, p.connection, write_line(Object{{"account", Value::unsigned_literal(p.account)}, {"character", Value::unsigned_literal(p.character)},
            {"subject", p.subject}, {"address", p.address}, {"unprotectedPlatform", p.unprotected_platform}}));
    }
    void unregister_peer(U32 id) override { call(6, id); }
    void receive(U32 id, std::span<const std::byte> bytes) override { call(7, id, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}); }
    void receive_from(const AntiCheatHost& host, U32 id, std::span<const std::byte> bytes) override {
        call(7, id, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, &host);
    }
    void end_host(const AntiCheatHost& host, bool server) override { call(server ? 4 : 2, 0, {}, &host); }
    void tick(U32 tick) override { call(8, tick); }
    void forward(const Violation& v) override { call(9, v.connection, violation_json(v)); }
    void sanction(const PeerIdentity& p, PeerAction action, U32 seconds, std::string_view reason) override {
        call(10, p.connection, write_line(Object{{"action", int(action)}, {"seconds", Id(seconds)}, {"reason", reason}}));
    }
};
std::map<std::string, Managed> providers;
void fill(JageApi& t) {
    t.authority_declare = [](JageWorld* w, const char* name, U32 n, U32 kind) -> Id {
        auto* a = authority(w);
        return a && name && kind <= U32(CheckKind::Report) ? a->declare({name, n}, CheckKind(kind)) : 0;
    };
    t.authority_event_check = [](JageWorld* w, Id type, Id id, JageCheckFn fn, void* user) -> std::int32_t {
        auto* a = authority(w);
        if (!a) return 0;
        const CheckKey k{scripting::world_of(w).id(), type, id};
        auto& table = handlers();
        if (!fn) {
            table.erase(k);
            return a->check_event(type, id, nullptr, nullptr);
        }
        auto& h = table[k];
        h = {fn, user};
        return a->check_event(type, id, invoke, &h);
    };
    t.authority_query = [](void* ptr, U32 op, Id a, Id b, double* out) -> std::int32_t {
        if (!ptr || !out) return 0;
        const auto& c = *static_cast<CheckContext*>(ptr);
        if (op == 1) { *out = c.distance(Entity::from_id(a), Entity::from_id(b)); return 1; }
        if (op == 2) return c.line_of_sight(Entity::from_id(a), Entity::from_id(b));
        schema::Vec3 p;
        if (!c.position_at(Entity::from_id(a), p)) return 0;
        out[0] = double(p.x); out[1] = double(p.y); out[2] = double(p.z);
        return 1;
    };
    t.authority_report = [](JageWorld* w, Id c, Id check, double measured, double limit, Id detail) -> std::int32_t {
        auto* a = authority(w);
        return a ? 1 + int(a->report(Entity::from_id(c), check, measured, limit, detail)) : 0;
    };
    t.authority_report_player = [](JageWorld* w, Id c, Id target, Id category, const char* text, U32 n) -> std::int32_t {
        auto* a = authority(w);
        return a && a->report_player(Entity::from_id(c), Entity::from_id(target), category, {text, n});
    };
    t.authority_allow = [](JageWorld* w, Id e, U32 kind, U32 ticks) -> std::int32_t {
        auto* a = authority(w);
        if (!a || (kind != U32(CheckKind::Teleport) && kind != U32(CheckKind::Movement))) return 0;
        a->allow(Entity::from_id(e), CheckKind(kind), ticks);
        return 1;
    };
    t.authority_score = [](JageWorld* w, Id e) -> U32 {
        auto* a = authority(w);
        return a ? a->score(Entity::from_id(e)) : 0;
    };
    t.authority_ledger = [](JageWorld* w, const char* name, U32 n, std::int64_t amount, U32 burn) -> std::int32_t {
        auto* a = authority(w);
        return a && (burn ? a->burn({name, n}, amount) : a->mint({name, n}, amount));
    };
    t.authority_set_policy = [](JageWorld* w, const char* json, U32 n) -> std::int32_t {
        auto* a = authority(w);
        std::string error;
        return a && a->set_policy({json, n}, error);
    };
    t.authority_policy_snapshot = [](JageWorld* w, char* out, U32 size) -> U32 {
        auto* a = authority(w);
        return a ? copy(a->policy(), out, size) : 0;
    };
    t.authority_violations_snapshot = [](JageWorld* w, char* out, U32 size) -> U32 {
        auto* a = authority(w);
        if (!a) return 0;
        std::string json = "[";
        for (const auto& v : a->this_tick()) {
            if (json.size() > 1) json += ',';
            json += violation_json(v);
        }
        return copy(json + "]", out, size);
    };
    t.anticheat_register = [](const char* name, U32 n, const char* version, U32 size, U32 roles, JageProviderFn fn, void* user) -> std::int32_t {
        std::string key(name, n);
        if (!fn) {
            const auto it = providers.find(key);
            if (it == providers.end() || it->second.user != user) return 0;
            unregister_provider(it->second);
            providers.erase(it);
            return 1;
        }
        if (providers.contains(key)) return 0;
        auto& p = providers[key];
        p.name = key; p.version.assign(version, size); p.roles = roles; p.fn = fn; p.user = user;
        if (register_provider(p)) return 1;
        providers.erase(key);
        return 0;
    };
    t.anticheat_send = [](void* h, U32 c, const Byte* bytes, U32 n) {
        auto* p = static_cast<AntiCheatHost*>(h);
        return p && (bytes || !n) && n <= kMaxProviderMessage && p->send(p->self, c, std::as_bytes(std::span(bytes, n))) ? 1 : 0;
    };
    t.anticheat_local_state = [](void* h, U32 state, U32 reason, const char* text, U32 n) {
        if (auto* p = static_cast<AntiCheatHost*>(h)) p->local_state(p->self, Integrity(state), reason, {text, n});
    };
    t.anticheat_peer_state = [](void* h, U32 c, U32 state) {
        if (auto* p = static_cast<AntiCheatHost*>(h)) p->peer_state(p->self, c, Integrity(state));
    };
    t.anticheat_peer_action = [](void* h, U32 c, U32 action, U32 reason, const char* text, U32 n) {
        if (auto* p = static_cast<AntiCheatHost*>(h)) p->peer_action(p->self, c, PeerAction(action), reason, {text, n});
    };
    t.anticheat_info_snapshot = [](JageWorld* w, char* out, U32 size) -> U32 {
        if (!w) return 0;
        auto& world = scripting::world_of(w);
        if (auto* s = server_of(world)) return copy(s->protection().snapshot(), out, size);
        if (auto* c = client_of(world)) return copy(c->protection().snapshot(), out, size);
        return 0;
    };
}
const schema::Registration registration{[] {
    scripting::provide(&fill);
    scripting::on_world_released([](JageWorld* w) {
        const auto id = scripting::world_of(w).id();
        std::erase_if(handlers(), [&](const auto& row) { return std::get<0>(row.first) == id; });
    });
}};
}
}
JAGE_FP_STRICT_END
