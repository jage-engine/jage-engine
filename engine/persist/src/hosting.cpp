#include "jage/persist/hosting.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdio>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/persist/settings_json.hpp"

namespace jage::persist {

using core::json::Type;
using core::json::Value;

constinit core::Registry<HostingProvider> hosting_provider_registry{"hosting providers", "persist", [](const HostingProvider& p) noexcept { return p.name; }};

namespace {

// What every provider understands.
constexpr std::array<std::string_view, 21> kOpenKeys{"provider", "name", "project", "world", "content", "origin", "warm", "spawn", "kill_y", "linger", "drain_notice", "authority", "authority_file",
                                                     "arrival_wait_seconds", "release_gate", "release_wait_seconds", "content_retry_seconds", "held_events", "held_bytes", "admission_events", "save"};

bool holds(std::span<const std::string_view> keys, std::string_view key) { return std::find(keys.begin(), keys.end(), key) != keys.end(); }

struct OpenServer final : HostedWorld::Owner, HostedServer::Owner {
    explicit OpenServer(OpenServerConfig c)
        : name(std::move(c.name)), save(std::move(c.save)), world(*this, counters, "server " + name), players(*this, world, counters, std::move(c.server)) {}
    ~OpenServer() { world.stop(); }

    void post(std::function<void()> fn) override {
        std::lock_guard lock(mutex);
        posted.push_back(std::move(fn));
    }
    void refuse_login(ecs::Entity connection, std::uint64_t character, ZoneRefusalCode code, const std::string& why) override { players.refuse(connection, character, code, why); }
    void commit_patch(KvBatch& batch, std::function<void(bool, const std::string&)> done) override {
        std::string error;
        const bool ok = save->commit(batch, error);
        if (!ok) core::emit(core::Severity::Error, "persist", "server " + name + ": the applied release was not stored: " + error);
        if (done) done(ok, error);
    }
    std::uint64_t capture_streamed(KvBatch& batch, std::uint64_t stored, std::string& why) override {
        if (save == nullptr) { why = "server " + name + " was hosted without a store to save its world to (save)"; return 0; }
        if (world.residency() == nullptr) { why = "server " + name + " streams no world: a scene's objects are the game's to save"; return 0; }
        return world.capture_states(batch, stored);
    }
    bool patch_content(std::string_view origin, std::string& error) override {
        std::string from;
        if (!world.patch_origin(origin, from, error)) return false;
        world.start_patch(from, [this](bool ok, const Value&, const std::string& why) {
            if (!ok) core::emit(core::Severity::Error, "persist", "server " + name + ": the content patch failed: " + why);
        });
        return true;
    }

    void ops(const sim::Tick& tick) {
        world.begin_step(tick.step);
        std::vector<std::function<void()>> now;
        {
            std::lock_guard lock(mutex);
            now.swap(posted);
        }
        for (const auto& fn : now) fn();
        if (world.announces()) world.take_client_releases();
        players.close_refused();
        if (world.content_missing()) world.retry_content();
        if (take_termination() && !players.notice_begun()) {
            core::emit(core::Severity::Info, "persist", "server " + name + ": terminated");
            if (!players.begin_notice("signal")) request_exit(0);
        }
        if (players.step_notice()) request_exit(0);
        if (!warned_records && records->entity_count() != 0) {
            warned_records = true;
            core::emit(core::Severity::Warning, "persist", "server " + name + ": " + std::to_string(records->entity_count()) + " entities carry ZoneRecord, and nothing here stores world records");
        }
    }
    void logins() {
        if (world.content_missing()) {
            const std::string why = "the server lacks packages of its content release";
            players.refuse_requests(ZoneRefusalCode::ContentMissing, why, world.missing_told());
            players.refuse_waits(ZoneRefusalCode::ContentMissing, why, world.missing_told());
            return;
        }
        players.step_waits();
        players.logins();
    }
    void track() {
        players.track();
        if (world.residency() != nullptr && !world.content_missing()) world.adopt_marked(streaming::kNoChunk, false);
    }

    const std::string name;
    const std::shared_ptr<KvStore> save;
    HostedServerCounters counters;
    HostedWorld world;
    HostedServer players;
    std::unique_ptr<ecs::Query> records;
    bool warned_records = false;
    std::mutex mutex;
    std::vector<std::function<void()>> posted;
};

void add(replication::Session& server, std::string_view name, void (*fn)(ecs::World&, const sim::Tick&, void*), OpenServer* user) {
    sim::System s = sim::declared(name);
    s.main = fn;
    s.user = user;
    (void)server.simulation().add(std::move(s));
}

}  // namespace

bool OpenServerConfig::from_json(const Value& v, OpenServerConfig& out, std::string& error) {
    if (v.type() != Type::Object) { error = "the server's settings are a JSON object"; return false; }
    const auto text = [&](const char* key, std::string& dst) {
        const Value* x = v.find(key);
        if (x == nullptr) return true;
        if (x->type() != Type::String) { error = std::string(key) + " takes a text"; return false; }
        dst = x->as_string();
        return true;
    };
    const auto number = [&](const char* key, double low, double high, double& dst) { return detail::read_number(v, key, low, high, dst, error); };
    const auto count = [&](const char* key, double low, double high, std::uint32_t& dst) { return detail::read_count(v, key, low, high, dst, error); };
    if (!text("name", out.name) || !text("project", out.server.project) || !text("world", out.world.world) || !text("content", out.world.content_base) || !text("origin", out.world.origin) ||
        !text("authority_file", out.server.authority_file))
        return false;
    if (const Value* x = v.find("authority")) out.server.authority = x->type() == Type::String ? x->as_string() : stored_json(*x);
    if (!number("linger", 0, 3600, out.server.linger_seconds) || !number("drain_notice", 0, 1e9, out.server.drain_notice) || !number("arrival_wait_seconds", 1, 600, out.world.arrival_wait_seconds) ||
        !number("release_wait_seconds", 1, 3600, out.world.release_wait_seconds) || !number("content_retry_seconds", 0.1, 3600, out.world.content_retry_seconds) ||
        !count("held_events", 1, 65536, out.held.events) || !count("held_bytes", 1024, 16777216, out.held.bytes) || !count("admission_events", 1, 65536, out.held.admission_events))
        return false;
    if (double y = 0; v.find("kill_y") != nullptr) {
        if (!number("kill_y", -1e9, 1e9, y)) return false;
        out.server.bounds.set = true;
        out.server.bounds.kill_y = y;
    }
    if (const Value* x = v.find("release_gate")) {
        if (x->type() != Type::Bool) { error = "release_gate takes true or false"; return false; }
        out.world.release_gate = x->as_bool();
    }
    if (const Value* x = v.find("warm")) {
        if (x->type() != Type::Array) { error = "warm takes a list of chunk keys"; return false; }
        for (const Value& c : x->as_array()) {
            if (c.type() != Type::String) { error = "warm takes a list of chunk keys"; return false; }
            out.world.warm.push_back(c.as_string());
        }
    }
    if (const Value* x = v.find("spawn")) {
        const bool three = x->type() == Type::Array && x->as_array().size() == 3 && std::all_of(x->as_array().begin(), x->as_array().end(), [](const Value& c) { return c.is_number(); });
        if (!three) { error = "spawn takes three numbers"; return false; }
        const auto& p = x->as_array();
        const schema::Vec3 at{static_cast<float>(p[0].as_double()), static_cast<float>(p[1].as_double()), static_cast<float>(p[2].as_double())};
        out.world.spawn = at;
        out.server.bounds.respawn = schema::Vec3d{p[0].as_double(), p[1].as_double(), p[2].as_double()};
    }
    if (const Value* x = v.find("save")) {
        out.save = x->type() == Type::Int ? open_store(static_cast<std::uint64_t>(x->as_int())) : nullptr;
        if (out.save == nullptr) { error = "save names no open store"; return false; }
    }
    return true;
}

HostedServer* attach_open_server(replication::Session& server, OpenServerConfig config, std::string& error) {
    if (server.server() == nullptr) { error = "a hosted server runs on a server session"; return nullptr; }
    if (config.name.empty()) config.name = server.name();
    if (const HostedServer* s = HostedServer::of(server.world())) { error = "server " + config.name + ": the world is hosted already, by " + s->label(); return nullptr; }
    if (!config.world.world.empty() && config.server.project.empty()) { error = "the world " + config.world.world + " needs the project it is a document of"; return nullptr; }
    (void)replication::host(server, config.name);
    // beside the store that names the release: a cleaned cache folder must not leave a server without its content
    if (config.world.cache.empty())
        config.world.cache = config.save != nullptr ? platform::join(config.save->directory(), "content") : platform::join(platform::engine_cache_directory(), "content/" + config.name);
    HostedWorldConfig hc = std::move(config.world);
    const std::string folder = config.server.project;
    const replication::HeldLimits held = config.held;
    auto s = std::make_shared<OpenServer>(std::move(config));
    OpenServer* p = s.get();
    server.server()->set_held_limits(held);
    p->players.attach(server);
    scene::Project project;
    if (!folder.empty() && !open_hosted_project(project, folder, error)) { error = "the server's project: " + error; return nullptr; }
    if (!p->players.load_policy({}, error)) return nullptr;
    if (!hc.world.empty() && !p->world.open(server, std::move(hc), project, p->save.get(), error)) return nullptr;
    if (p->save != nullptr && p->world.residency() == nullptr)
        core::emit(core::Severity::Warning, "persist", "server " + p->name + " streams no world, so its save store gets no world state: a scene's objects are the game's to save");
    p->records = std::make_unique<ecs::Query>(server.world(), ecs::QueryDesc{{ecs::type_id<ZoneRecord>()}, {}, {}, {}, true});
    add(server, "persist.server.ops", [](ecs::World&, const sim::Tick& t, void* u) { static_cast<OpenServer*>(u)->ops(t); }, p);
    if (p->world.residency() != nullptr) {
        add(server, "persist.server.stream", [](ecs::World&, const sim::Tick& t, void* u) { static_cast<OpenServer*>(u)->world.stream(t); }, p);
        add(server, "persist.server.border", [](ecs::World&, const sim::Tick&, void* u) { static_cast<OpenServer*>(u)->world.border(); }, p);
        add(server, "persist.server.commit", [](ecs::World&, const sim::Tick& t, void* u) { static_cast<OpenServer*>(u)->world.commit_stream(t); }, p);
    }
    add(server, "persist.server.cleanup", [](ecs::World&, const sim::Tick& t, void* u) { static_cast<OpenServer*>(u)->players.cleanup(t); }, p);
    add(server, "persist.server.logins", [](ecs::World&, const sim::Tick&, void* u) { static_cast<OpenServer*>(u)->logins(); }, p);
    add(server, "persist.server.failsafe", [](ecs::World&, const sim::Tick&, void* u) { static_cast<OpenServer*>(u)->players.failsafe(); }, p);
    add(server, "persist.server.track", [](ecs::World&, const sim::Tick&, void* u) { static_cast<OpenServer*>(u)->track(); }, p);
    server.attach(std::move(s));
    core::emit(core::Severity::Info, "persist", "server " + p->name + " hosts " + (folder.empty() ? std::string("no world of its own") : "the project " + folder) + (p->save ? ", its game saves the world" : ""));
    return &p->players;
}

namespace {

// The provider the settings name, null for the open server; false when one is missing or a key is not its own.
bool choose_provider(const Value& settings, const HostingProvider*& chosen, std::string& error) {
    if (settings.type() != Type::Object) { error = "the server's settings are a JSON object"; return false; }
    const auto providers = hosting_provider_registry.all();
    if (hosting_provider_registry.refused() != 0) { error = "a hosting provider of this build was refused when it registered (the log names it)"; return false; }
    const Value* named = settings.find("provider");
    if (named != nullptr && named->type() != Type::String) { error = "provider takes a name"; return false; }
    const std::string wanted = named != nullptr ? named->as_string() : std::string();
    chosen = wanted.empty() ? nullptr : hosting_provider_registry.find(wanted);
    if (!wanted.empty() && chosen == nullptr) { error = "this build has no hosting provider " + wanted; return false; }
    for (const auto& [key, value] : settings.as_object()) {
        if (holds(kOpenKeys, key) || (chosen != nullptr && holds(chosen->keys, key))) continue;
        const auto owner = std::find_if(providers.begin(), providers.end(), [&](const HostingProvider& p) { return holds(p.keys, key); });
        if (owner == providers.end()) error = "no hosting provider knows the setting " + key;
        else error = "the setting " + key + " belongs to the hosting provider " + std::string(owner->name) + ", and this server names " + (wanted.empty() ? std::string("none") : wanted);
        return false;
    }
    return true;
}

}  // namespace

bool check_hosted(const Value& settings, std::string& error) {
    const HostingProvider* chosen = nullptr;
    if (!choose_provider(settings, chosen, error)) return false;
    if (chosen != nullptr) return chosen->check == nullptr || chosen->check(settings, error);
    OpenServerConfig config;
    return OpenServerConfig::from_json(settings, config, error);
}

bool attach_hosted(replication::Session& server, const Value& settings, std::string& error) {
    const HostingProvider* chosen = nullptr;
    if (!choose_provider(settings, chosen, error)) return false;
    if (chosen != nullptr) return chosen->attach(server, settings, error);
    OpenServerConfig config;
    return OpenServerConfig::from_json(settings, config, error) && attach_open_server(server, std::move(config), error) != nullptr;
}

}  // namespace jage::persist

JAGE_SYSTEM("persist.server.ops", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN).doc("hosted server: what its content patch posted, clients' releases, the close of refused logins, a termination signal and the notice before the end (manual 33)");
}
JAGE_SYSTEM("persist.server.stream", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 1).doc("hosted server of a streamed world: sources onto new player bodies, their positions, the residency's update at the tick's start");
}
JAGE_SYSTEM("persist.server.cleanup", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 2).doc("hosted server: a player body whose connection is gone lingers, or is marked ZoneLeaving for one step and despawned");
}
JAGE_SYSTEM("persist.server.logins", "persist") {
    s.group(jage::schema::SystemGroup::Input).order(INT_MIN + 3).doc("hosted server: a login takes its lingering body back, waits for its character's earlier session, for the release and for the ground, then goes to the game");
}
JAGE_SYSTEM("persist.server.border", "persist") {
    s.group(jage::schema::SystemGroup::Simulation).order(INT_MAX - 10).doc("hosted server of a streamed world: a player body that stepped into a chunk that is not activated stands at its last position in one that is");
}
JAGE_SYSTEM("persist.server.failsafe", "persist") {
    s.group(jage::schema::SystemGroup::Simulation).order(INT_MAX - 8).doc("hosted server: a body below the kill height is recovered: a player to the respawn point, anything else removed");
}
JAGE_SYSTEM("persist.server.commit", "persist") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-1001).doc("hosted server of a streamed world: the chunk activation due this tick, before physics.step");
}
JAGE_SYSTEM("persist.server.track", "persist") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(INT_MAX - 3).doc("hosted server: the body a character's connection drives becomes its character's; marked chunk objects are adopted");
}
