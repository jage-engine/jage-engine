#include "jage/persist/hosted_server.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <span>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/server_exit.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/authority.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

namespace jage::persist {
namespace {

using core::json::Value;
using replication::NetAccount;
using replication::NetActor;
using replication::NetActorKind;
using replication::NetAdmission;
using replication::NetConnectionId;
using replication::NetEventSource;
using replication::NetOwner;

double seconds_now() { return static_cast<double>(platform::monotonic_ns()) / 1e9; }
std::uint64_t linger_steps(double seconds, std::uint32_t base_hz) noexcept {
    if (!(seconds > 0.0) || base_hz == 0) return 0;
    return std::max<std::uint64_t>(1, core::saturate_cast<std::uint64_t>(std::round(seconds * static_cast<double>(base_hz))));
}

// How long the ground of a login handed back is held for a game that does not decide.
constexpr double kHandedSeconds = 60;

std::mutex g_servers_mutex;
std::map<const ecs::World*, HostedServer*>& servers() {
    static std::map<const ecs::World*, HostedServer*> m;
    return m;
}

}  // namespace

HostedServer::HostedServer(Owner& owner, HostedWorld& world, HostedServerCounters& counters, HostedServerConfig config)
    : owner_(owner), world_(world), counters_(counters), config_(std::move(config)) {}

HostedServer::~HostedServer() {
    if (w_ == nullptr) return;
    std::lock_guard lock(g_servers_mutex);
    if (servers().erase(w_) != 0) server_gone();
}

void HostedServer::attach(replication::Session& session) {
    session_ = &session;
    w_ = &session.world();
    ecs::World& w = *w_;
    using Q = ecs::QueryDesc;
    requests_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<NetAdmission>(), ecs::type_id<NetEventSource>()}, {}, {}, {}, false});
    connections_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<replication::NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    actors_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<NetActor>(), ecs::type_id<NetOwner>()}, {ecs::type_id<replication::NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    persistent_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<PersistentActor>()}, {}, {}, {}, false});
    lingering_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<ZoneLinger>()}, {}, {}, {}, true});
    leaving_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<ZoneLeaving>()}, {}, {}, {}, true});
    owned_q_ = std::make_unique<ecs::Query>(w, Q{{ecs::type_id<NetOwner>(), ecs::type_id<replication::NetAutoCommandTarget>(), ecs::type_id<replication::NetGhost>()}, {ecs::type_id<replication::NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    std::lock_guard lock(g_servers_mutex);
    if (servers().insert_or_assign(w_, this).second) server_attached();
}

HostedServer* HostedServer::of(const ecs::World& w) noexcept {
    std::lock_guard lock(g_servers_mutex);
    const auto it = servers().find(&w);
    return it != servers().end() ? it->second : nullptr;
}

bool HostedServer::load_policy(std::string stored, std::string& error) {
    std::string policy, text;
    if (!config_.project.empty() && platform::read_text(platform::join(config_.project, "project.json"), text)) {
        Value project;
        core::json::ParseError pe;
        if (core::json::parse(text, project, pe))
            if (const Value* a = project.find("authority")) policy = stored_json(*a);
    }
    if (!config_.authority.empty()) policy = config_.authority;
    if (!stored.empty()) policy = std::move(stored);
    if (!config_.authority_file.empty() && !platform::read_utf8_text(config_.authority_file, policy, error)) return false;
    if (policy.empty() || session_->server()->authority().set_policy(policy, error)) return true;
    error += ". Supply a valid replacement with --authority <file>";
    return false;
}

std::uint32_t HostedServer::players() const {
    std::uint32_t n = 0;
    connections_q_->each_chunk([&](ecs::ChunkView& v) { n += v.count; });
    return n;
}

std::uint32_t HostedServer::lingering() const { return static_cast<std::uint32_t>(lingering_q_->entity_count()); }

bool HostedServer::refused_open() const {
    return std::any_of(turned_away_.begin(), turned_away_.end(), [&](std::uint64_t id) { return w_->alive(ecs::Entity::from_id(id)); });
}

bool HostedServer::waits_for_earlier(std::uint64_t character) const {
    return std::any_of(earlier_.begin(), earlier_.end(), [&](const Earlier& e) { return e.login.second.ticket.character == character; });
}

std::vector<std::pair<ecs::Entity, ecs::Entity>> HostedServer::requests() const {
    std::vector<std::pair<ecs::Entity, ecs::Entity>> out;
    requests_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto from = v.get_read<NetEventSource>();
        for (std::uint32_t i = 0; i < v.count; ++i) out.emplace_back(ids[i], ecs::Entity::from_id(from[i].connection.id));
    });
    return out;
}

void HostedServer::forget_admitting(std::uint64_t character, ecs::Entity connection) {
    if (const auto it = admitting_.find(character); it != admitting_.end() && it->second == connection) admitting_.erase(it);
}

// The request as the hosting layer made it.
void HostedServer::hand_back(ecs::Entity connection, const NetAdmission& a) {
    if (!w_->alive(connection) || turned_away(connection)) return;
    handed_back_.insert(connection.id());
    const ecs::Entity r = w_->create<NetAdmission, NetEventSource>();
    *w_->get<NetAdmission>(r) = a;
    w_->get<NetEventSource>(r)->connection = schema::EntityRef{connection.id()};
}

void HostedServer::close_later(ecs::Entity connection, std::uint16_t code) {
    session_->server()->drop_held(connection);
    to_close_.push_back(Closing{connection, seconds_now() + 2.5, code});
}

// The connection stays 2.5 s: time for the reliable event's resends.
void HostedServer::refuse(ecs::Entity connection, std::uint64_t character, ZoneRefusalCode code, const std::string& why, std::string_view told) {
    core::emit(core::Severity::Warning, "persist", "character " + std::to_string(character) + " was not admitted (" + std::string(zone_refusal_name(code)) + "): " + why);
    if (!w_->alive(connection) || !turned_away_.insert(connection.id()).second) return;
    ++counters_.refused;
    // its admission request goes in this step: a game's own admission must not take it in the 2.5 s before the close
    for (const auto& [request, from] : requests()) if (from == connection) w_->destroy(request);
    ZoneRefusal r;
    r.code = static_cast<std::uint16_t>(code);
    std::string_view text = told.empty() ? std::string_view(why) : told;
    if (text.size() > 256) {
        std::size_t cut = 256;
        while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
        text = text.substr(0, cut);
    }
    set_payload(r.text, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    close_later(connection, r.code);
    (void)session_->server()->send(r, connection, true);
}

void HostedServer::refuse_requests(ZoneRefusalCode code, const std::string& why, std::string_view told, bool but_lingering) {
    for (const auto& [request, connection] : requests()) {
        const std::uint64_t character = w_->get_read<NetAdmission>(request)->ticket.character;
        if (but_lingering)
            if (const auto it = body_of_.find(character); it != body_of_.end() && w_->alive(it->second) && w_->has<ZoneLinger>(it->second)) continue;
        refuse(connection, character, code, why, told);
        if (w_->alive(request)) w_->destroy(request);
    }
}

void HostedServer::refuse_waits(ZoneRefusalCode code, const std::string& why, std::string_view told) {
    for (const auto& [connection, a] : spawn_held_) if (w_->alive(connection)) refuse(connection, a.ticket.character, code, why, told);
    spawn_held_.clear();
    for (const GroundWait& g : ground_) {
        world_.drop_pose(g.login.first);
        if (g.handed == 0 && w_->alive(g.login.first)) refuse(g.login.first, g.login.second.ticket.character, code, why, told);
    }
    ground_.clear();
}

void HostedServer::forget_login(ecs::Entity connection) {
    turned_away_.insert(connection.id());
    session_->server()->drop_held(connection);
    std::erase_if(to_close_, [&](const Closing& x) { return x.connection == connection; });
}

void HostedServer::close_refused(bool all) {
    const double now = seconds_now();
    std::erase_if(to_close_, [&](const Closing& c) {
        if (!all && now < c.at) return false;
        if (w_->alive(c.connection)) {
            w_->add(c.connection, ecs::type_id<replication::NetDisconnectRequest>());
            w_->get<replication::NetDisconnectRequest>(c.connection)->game_code = c.code;
        }
        return true;
    });
    std::erase_if(turned_away_, [&](std::uint64_t id) { return !w_->alive(ecs::Entity::from_id(id)); });
}

// The later login closes the earlier connection with the code for it; a close already asked keeps its code.
void HostedServer::close_earlier_login(ecs::Entity old) {
    if (w_->has<replication::NetDisconnectRequest>(old)) return;
    w_->add(old, ecs::type_id<replication::NetDisconnectRequest>());
    w_->get<replication::NetDisconnectRequest>(old)->game_code = static_cast<std::uint16_t>(ZoneRefusalCode::LoggedInElsewhere);
}

// A login of a character whose body waits, or was kept by the game, takes that body.
bool HostedServer::reattach(ecs::Entity connection, ecs::Entity body) {
    if (!w_->alive(connection) || !w_->has<NetConnectionId>(connection) || w_->has<ZoneLeaving>(body)) return false;
    const bool lingers = w_->has<ZoneLinger>(body);
    if (const NetOwner* o = w_->get_read<NetOwner>(body); !lingers && o != nullptr && o->connection > 0) return false;
    const std::int32_t id = w_->get_read<NetConnectionId>(connection)->value;
    if (lingers) w_->remove(body, ecs::type_id<ZoneLinger>());
    if (!w_->has<NetOwner>(body)) w_->add(body, ecs::type_id<NetOwner>());
    w_->get<NetOwner>(body)->connection = id;
    w_->add(connection, ecs::type_id<replication::NetApproved>());
    w_->add(connection, ecs::type_id<replication::NetInGame>());
    if (replication::NetCommandTarget* t = w_->get<replication::NetCommandTarget>(connection)) t->target = schema::EntityRef{body.id()};
    ++counters_.reattached;
    const PersistentActor* p = w_->get_read<PersistentActor>(body);
    const std::uint64_t character = p != nullptr ? p->character : 0;
    session_->server()->authority().allow(body, replication::CheckKind::Teleport, 2);
    if (p != nullptr) owner_.taken_back(connection, body, character);
    core::emit(core::Severity::Info, "persist", "character " + std::to_string(character) + " took its " + (lingers ? "waiting" : "kept") + " body back on connection " + std::to_string(id));
    return true;
}

void HostedServer::admit(ecs::Entity connection, const NetAdmission& a, ecs::Entity request) {
    if (turned_away(connection)) {
        if (w_->alive(request)) w_->destroy(request);
        return;
    }
    if (owner_.admit(connection, a, request)) return;
    // the game spawns it: a second login of the character waits for that body
    admitting_[a.ticket.character] = connection;
    if (!w_->alive(request)) hand_back(connection, a);
}

// Each tick: what waited for the guest spawn's chunk or for the ground of its pose goes to the game, or is refused.
void HostedServer::step_waits() {
    if (!spawn_held_.empty()) {
        const bool waits = world_.spawn_waits();
        if (!waits || world_.spawn_failed()) {
            for (const auto& [connection, a] : std::exchange(spawn_held_, {})) {
                if (!w_->alive(connection)) continue;
                if (waits) refuse(connection, a.ticket.character, ZoneRefusalCode::ContentMissing, "the chunk under the guest spawn failed to load");
                else hand_back(connection, a);
            }
        }
    }
    const double now = seconds_now();
    std::erase_if(ground_, [&](GroundWait& g) {
        const auto& [connection, a] = g.login;
        const replication::NetConnection* nc = w_->alive(connection) ? w_->get_read<replication::NetConnection>(connection) : nullptr;
        // the source stays until the body has its own, or the game let the login lie
        if (nc == nullptr || nc->state == replication::NetLinkState::Disconnected || turned_away(connection) || w_->has<replication::NetApproved>(connection) || (g.handed != 0 && now - g.handed > kHandedSeconds)) {
            world_.drop_pose(connection);
            return true;
        }
        if (g.handed != 0) return false;
        std::string why;
        const HostedWorld::Pose at = world_.pose_state(connection, now, why);
        if (at == HostedWorld::Pose::Waiting) return false;
        if (at == HostedWorld::Pose::Ready) {
            g.handed = now;
            hand_back(connection, a);
            return false;
        }
        world_.drop_pose(connection);
        refuse(connection, a.ticket.character, ZoneRefusalCode::ContentMissing, why, world_.missing_told());
        return true;
    });
}

HostedServer::Ground HostedServer::hold_admission(ecs::Entity connection, const schema::Vec3& position, std::string& why) {
    if (!w_->alive(connection) || !w_->has<NetConnectionId>(connection)) { why = "the entity is no connection of this server"; return Ground::Refused; }
    if (turned_away(connection)) { why = "the connection was refused"; return Ground::Refused; }
    ecs::Entity request{};
    for (const auto& [r, from] : requests()) if (from == connection) request = r;
    if (!w_->alive(request)) { why = "the connection has no admission request"; return Ground::Refused; }
    const NetAdmission a = *w_->get_read<NetAdmission>(request);
    const bool finite = std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z);
    if (!finite) world_.drop_pose(connection);
    const HostedWorld::Pose at = finite ? world_.hold_pose(connection, scene::to_world(*w_, position), why) : HostedWorld::Pose::Refused;
    std::erase_if(ground_, [&](const GroundWait& g) { return g.login.first == connection; });
    if (at == HostedWorld::Pose::Ready) return Ground::Ready;
    w_->destroy(request);
    if (!finite) {
        why = "the position its game names is not finite";
        refuse(connection, a.ticket.character, ZoneRefusalCode::RecordUnreadable, why, "the server cannot read where this character stood");
        return Ground::Refused;
    }
    if (at == HostedWorld::Pose::Refused) {
        refuse(connection, a.ticket.character, ZoneRefusalCode::ContentMissing, why, world_.missing_told());
        return Ground::Refused;
    }
    handed_back_.erase(connection.id());
    ground_.push_back(GroundWait{{connection, a}});
    return Ground::Waiting;
}

void HostedServer::drop_logins(const std::function<bool(ecs::Entity, const NetAdmission&)>& drop) {
    std::erase_if(earlier_, [&](const Earlier& e) { return drop(e.login.first, e.login.second); });
    std::erase_if(spawn_held_, [&](const Login& h) { return drop(h.first, h.second); });
    std::erase_if(ground_, [&](const GroundWait& g) {
        if (!drop(g.login.first, g.login.second)) return false;
        world_.drop_pose(g.login.first);
        return true;
    });
}

// Input: bodies back before the game sees the request; a second login waits until the first body left.
void HostedServer::logins() {
    const double now = seconds_now();
    std::vector<Earlier> still;
    for (Earlier& e : std::exchange(earlier_, {})) {
        const auto& [connection, a] = e.login;
        if (!w_->alive(connection)) continue;
        const std::uint64_t character = a.ticket.character;
        owner_.arrives(a.ticket);
        const auto it = body_of_.find(character);
        const bool body = it != body_of_.end() && w_->alive(it->second);
        if (body && reattach(connection, it->second)) continue;
        if (const auto in = admitting_.find(character); in != admitting_.end() && !w_->alive(in->second)) admitting_.erase(in);
        if (body || admitting_.contains(character)) {
            // the earlier login's body, or its record on the way: that login is closed and this one takes the body through the linger
            if (body)
                if (const NetOwner* o = w_->get_read<NetOwner>(it->second))
                    if (const ecs::Entity old = session_->server()->connection(o->connection); w_->alive(old) && old != connection) close_earlier_login(old);
            if (const auto in = admitting_.find(character); in != admitting_.end() && w_->alive(in->second) && in->second != connection) close_earlier_login(in->second);
            if (now - e.since > 10.0) refuse(connection, character, ZoneRefusalCode::EarlierSession, "its earlier session did not end", "the character's earlier session has not ended yet");
            else still.push_back(e);
            continue;
        }
        admit(connection, a, ecs::Entity{});
    }
    earlier_ = std::move(still);
    const auto found = requests();
    for (const auto& [request, connection] : found) {
        if (!w_->alive(request)) continue;  // a refusal earlier in this loop took it
        const NetAdmission a = *w_->get_read<NetAdmission>(request);
        if (w_->alive(connection) && owner_.barred(connection, a)) {
            turned_away_.insert(connection.id());
            close_later(connection, 0);
            ++counters_.refused;
        }
        if (turned_away(connection)) {
            if (w_->alive(request)) w_->destroy(request);
            continue;
        }
        const bool again = handed_back_.contains(connection.id());
        if (world_.announces() && !world_.gated() && w_->alive(connection) && !again) world_.announce(connection);
        if (world_.gated() && w_->alive(connection) && !again && !world_.runs_release(connection)) {
            world_.hold_release(connection, a, now);
            if (w_->alive(request)) w_->destroy(request);
            continue;
        }
        if (a.ticket.character == 0 || !w_->alive(connection) || again) continue;
        owner_.arrives(a.ticket);
        const auto it = body_of_.find(a.ticket.character);
        if (it != body_of_.end() && w_->alive(it->second)) {
            if (reattach(connection, it->second)) {
                if (w_->alive(request)) w_->destroy(request);
                continue;
            }
            if (const NetOwner* o = w_->get_read<NetOwner>(it->second))
                if (const ecs::Entity old = session_->server()->connection(o->connection); w_->alive(old) && old != connection) close_earlier_login(old);
        } else if (!admitting_.contains(a.ticket.character)) {
            admit(connection, a, request);
            continue;
        }
        earlier_.push_back(Earlier{{connection, a}, now});
        if (w_->alive(request)) w_->destroy(request);
    }
    // a request that goes to the game (no record: a guest, a new character) waits for the guest spawn's chunk
    if (!world_.spawn_waits()) return;
    const bool failed = world_.spawn_failed();
    for (const auto& [request, connection] : requests()) {
        if (!w_->alive(request) || turned_away(connection)) continue;
        const NetAdmission a = *w_->get_read<NetAdmission>(request);
        w_->destroy(request);
        if (failed) { refuse(connection, a.ticket.character, ZoneRefusalCode::ContentMissing, "the chunk under the guest spawn failed to load"); continue; }
        handed_back_.erase(connection.id());
        spawn_held_.emplace_back(connection, a);
        ++counters_.held_admissions;
    }
}

// Input, after the receive: a body whose connection is gone is marked ZoneLeaving for one step, then despawned; with linger_seconds it waits first.
void HostedServer::cleanup(const sim::Tick& tick) {
    std::unordered_set<std::int32_t> open;
    connections_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto cid = v.get_read<NetConnectionId>();
        const auto nc = v.get_read<replication::NetConnection>();
        for (std::uint32_t i = 0; i < v.count; ++i) if (nc[i].state != replication::NetLinkState::Disconnected) open.insert(cid[i].value);
    });
    std::vector<ecs::Entity> gone, kept;
    std::vector<Leaver> characters;
    std::unordered_set<std::uint64_t> seen;
    // a body marked at the last run leaves now, unless the game gave it another owner in its marked step
    leaving_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto l = v.get_read<ZoneLeaving>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            seen.insert(ids[i].id());
            const NetOwner* o = w_->get_read<NetOwner>(ids[i]);
            if (o == nullptr || o->connection != l[i].connection) {
                kept.push_back(ids[i]);
                continue;
            }
            gone.push_back(ids[i]);
            if (const PersistentActor* p = w_->get_read<PersistentActor>(ids[i])) characters.push_back(Leaver{ids[i], p->character});
        }
    });
    for (const ecs::Entity e : kept) {
        w_->remove(e, ecs::type_id<ZoneLeaving>());
        ++counters_.kept;
    }
    for (const ecs::Entity e : owner_.leave_too(open)) if (w_->alive(e) && seen.insert(e.id()).second) gone.push_back(e);
    const bool may_mark = !notice_pending();
    std::vector<std::pair<ecs::Entity, std::int32_t>> marks;
    // a lingering body leaves when its step is reached or the game says so (a kill)
    if (may_mark) lingering_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto l = v.get_read<ZoneLinger>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if ((tick.step >= l[i].until || w_->has<ZoneLeaveAtOnce>(ids[i])) && !owner_.stays(ids[i]) && seen.insert(ids[i].id()).second) marks.emplace_back(ids[i], 0);
    });
    std::vector<ecs::Entity> linger;
    const auto consider = [&](ecs::Entity e, std::int32_t owner) {
        // a body the game kept (no live owner, not lingering) leaves when it is told to at once: the game's own word or a kick
        if (owner <= 0) {
            if (may_mark && w_->has<ZoneLeaveAtOnce>(e) && !w_->has<ZoneLinger>(e) && seen.insert(e.id()).second) marks.emplace_back(e, owner);
            return;
        }
        if ((open.contains(owner) && !w_->has<ZoneLeaveAtOnce>(e)) || !seen.insert(e.id()).second) return;
        if (config_.linger_seconds > 0 && w_->has<PersistentActor>(e) && !w_->has<ZoneLeaveAtOnce>(e)) linger.push_back(e);
        else if (may_mark && !owner_.stays(e)) marks.emplace_back(e, owner);
    };
    persistent_q_->each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (const NetOwner* o = w_->get_read<NetOwner>(v.entities()[i])) consider(v.entities()[i], o->connection);
    });
    actors_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto actor = v.get_read<NetActor>();
        const auto owner = v.get_read<NetOwner>();
        for (std::uint32_t i = 0; i < v.count; ++i) if (actor[i].kind == NetActorKind::Player) consider(ids[i], owner[i].connection);
    });
    for (const auto& [e, owner] : marks) {
        if (w_->has<ZoneLinger>(e)) w_->remove(e, ecs::type_id<ZoneLinger>());
        w_->add(e, ecs::type_id<ZoneLeaving>());
        w_->get<ZoneLeaving>(e)->connection = owner;
    }
    if (!linger.empty()) {
        const std::uint64_t wait_steps = linger_steps(config_.linger_seconds, session_->simulation().clock().base_hz);
        const std::uint64_t leave_step = wait_steps > std::numeric_limits<std::uint64_t>::max() - tick.step ? std::numeric_limits<std::uint64_t>::max() : tick.step + wait_steps;
        for (const ecs::Entity e : linger) {
            if (NetOwner* o = w_->get<NetOwner>(e)) o->connection = 0;
            w_->add(e, ecs::type_id<ZoneLinger>());
            w_->get<ZoneLinger>(e)->until = leave_step;
            ++counters_.lingered;
        }
        char text[96];
        std::snprintf(text, sizeof text, "%zu %s of lost connections %s %.1f s for %s characters", linger.size(), linger.size() == 1 ? "body" : "bodies",
                      linger.size() == 1 ? "waits" : "wait", config_.linger_seconds, linger.size() == 1 ? "its" : "their");
        core::emit(core::Severity::Info, "persist", text);
    }
    if (gone.empty()) return;
    const std::string note = owner_.leaving(characters);
    for (const ecs::Entity e : gone) {
        if (const PersistentActor* p = w_->get_read<PersistentActor>(e))
            if (const auto it = body_of_.find(p->character); it != body_of_.end() && it->second == e) body_of_.erase(it);
        session_->server()->authority().book(e, false);
        ecs::destroy_subtree(*w_, e);
        ++counters_.despawned;
    }
    core::emit(core::Severity::Info, "persist", "despawned " + std::to_string(gone.size()) + " bodies of disconnected players" + note);
}

// Simulation: below the kill height or beside the bounds a player goes to the respawn point, anything else is removed.
void HostedServer::failsafe() {
    if (!config_.bounds.set) return;
    if (scene::world_space(*w_) == scene::WorldSpace::Geodetic && scene::find_scene_origin(*w_) == nullptr) {
        config_.bounds.set = false;
        core::emit(core::Severity::Error, "persist", "the server runs a Geodetic world without an origin: metres name no place there, so no kill height and no bounds are kept");
        return;
    }
    scene::GridFrame grid;
    grid.update(*w_);
    const ZoneBounds& b = config_.bounds;
    const bool xz = b.min_x < b.max_x && b.min_z < b.max_z;
    std::vector<std::pair<ecs::Entity, bool>> out;
    actors_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto actor = v.get_read<NetActor>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            schema::Vec3d stands;
            if (!v.enabled(i) || !scene::place_of(*w_, ids[i], stands)) continue;
            const schema::Vec3d p = grid.from_world(stands);
            const bool outside = p.y < b.kill_y || (xz && (p.x < b.min_x - b.margin || p.x > b.max_x + b.margin || p.z < b.min_z - b.margin || p.z > b.max_z + b.margin));
            if (!outside || (p.y >= b.kill_y && owner_.passes_bounds(ids[i], stands))) continue;
            out.emplace_back(ids[i], actor[i].kind == NetActorKind::Player);
        }
    });
    for (const auto& [e, player] : out) {
        ++counters_.failsafes;
        if (player) {
            session_->server()->authority().allow(e, replication::CheckKind::Teleport, 2);
            (void)scene::move_to(*w_, e, grid.to_world(b.respawn));
            if (physics::CharacterMotor* m = w_->get<physics::CharacterMotor>(e)) stop_motor(*m);
        }
        else ecs::destroy_subtree(*w_, e);
    }
    if (!out.empty()) core::emit(core::Severity::Warning, "persist", "failsafe: " + std::to_string(out.size()) + " bodies left the world and were recovered");
}

// LateSimulation: the body a character's connection drives (its command target, else its own auto-targeted ghost) becomes its character's.
void HostedServer::track() {
    // the authority policy kicked these: their bodies leave without a linger
    for (const replication::Violation& v : session_->server()->authority().this_tick())
        if (v.response >= replication::Response::Kick)
            if (const auto it = body_of_.find(v.character); it != body_of_.end() && w_->alive(it->second)) w_->add(it->second, ecs::type_id<ZoneLeaveAtOnce>());
    std::vector<std::tuple<ecs::Entity, NetAccount, std::int32_t>> accounts;
    connections_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto cid = v.get_read<NetConnectionId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (const NetAccount* acc = w_->get_read<NetAccount>(ids[i]); acc != nullptr && acc->character != 0) accounts.emplace_back(ids[i], *acc, cid[i].value);
    });
    if (accounts.empty()) return;
    std::unordered_map<std::int32_t, ecs::Entity> auto_target;
    owned_q_->each_chunk([&](ecs::ChunkView& v) {
        const auto ids = v.entities();
        const auto o = v.get_read<NetOwner>();
        const auto at = v.get_read<replication::NetAutoCommandTarget>();
        for (std::uint32_t i = 0; i < v.count; ++i) if (at[i].enabled && o[i].connection > 0) auto_target.try_emplace(o[i].connection, ids[i]);
    });
    for (const auto& [connection, acc, id] : accounts) {
        if (turned_away(connection)) continue;  // a refused login binds no body
        if (const auto in = admitting_.find(acc.character); in != admitting_.end() && body_of_.contains(acc.character)) admitting_.erase(in);
        ecs::Entity body{};
        if (const replication::NetCommandTarget* t = w_->get_read<replication::NetCommandTarget>(connection); t != nullptr && t->target.id != 0) body = ecs::Entity::from_id(t->target.id);
        if (!w_->alive(body)) if (const auto it = auto_target.find(id); it != auto_target.end()) body = it->second;
        if (!w_->alive(body) || w_->has<PersistentActor>(body) || !owner_.binds(body)) continue;
        w_->add(body, ecs::type_id<PersistentActor>());
        *w_->get<PersistentActor>(body) = PersistentActor{acc.character, acc.account};
        body_of_[acc.character] = body;
        admitting_.erase(acc.character);
    }
}

void HostedServer::kick(std::uint64_t character, std::uint16_t code) {
    const auto close = [&](ecs::Entity c) {
        if (!w_->alive(c)) return;
        w_->add(c, ecs::type_id<replication::NetDisconnectRequest>());
        w_->get<replication::NetDisconnectRequest>(c)->game_code = code;
    };
    if (const auto it = body_of_.find(character); it != body_of_.end() && w_->alive(it->second)) {
        w_->add(it->second, ecs::type_id<ZoneLeaveAtOnce>());
        if (const NetOwner* o = w_->get_read<NetOwner>(it->second)) close(session_->server()->connection(o->connection));
    }
    // a login of the character still on its way in is closed too: its record fetch, its wait or its hold for the ground
    if (const auto in = admitting_.find(character); in != admitting_.end()) close(in->second);
    for (const Earlier& e : earlier_) if (e.login.second.ticket.character == character) close(e.login.first);
    for (const auto& [c, a] : spawn_held_) if (a.ticket.character == character) close(c);
    for (const GroundWait& g : ground_) if (g.login.second.ticket.character == character) close(g.login.first);
}

bool HostedServer::begin_notice(std::string_view source) {
    if (config_.drain_notice <= 0 || notice_ != Notice::Idle) return false;
    notice_source_ = source;
    notice_ = Notice::Requested;
    return true;
}

bool HostedServer::drain_ready() noexcept {
    if (notice_ != Notice::Waiting) return false;
    notice_ = Notice::Ready;
    return true;
}

bool HostedServer::step_notice() {
    if (notice_ == Notice::Requested) {
        notice_entity_ = w_->create<ZoneDrainNotice>();
        w_->get<ZoneDrainNotice>(notice_entity_)->source = schema::intern(notice_source_);
        notice_deadline_ = seconds_now() + config_.drain_notice;
        notice_ = Notice::Waiting;
        return false;
    }
    if (notice_ != Notice::Ready && (notice_ != Notice::Waiting || (w_->alive(notice_entity_) && seconds_now() < notice_deadline_))) return false;
    notice_ = Notice::Over;
    if (w_->alive(notice_entity_)) w_->destroy(notice_entity_);
    return true;
}

}  // namespace jage::persist
