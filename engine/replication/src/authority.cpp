#include "jage/replication/anticheat.hpp"
#include "jage/replication/authority.hpp"

#include <algorithm>
#include <cmath>
#include "jage/platform/time.hpp"
#include <cstring>
#include <limits>
#include <map>
#include <unordered_map>
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/lag.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::replication {
namespace {
using namespace core::json;
using core::fnv1a64;
using ecs::Entity;
using schema::Vec3;
using schema::Vec3d;
using U32 = std::uint32_t;
using Id = std::uint64_t;
struct Rule {
    Response response = Response::Log;
    U32 weight = 0;
};
struct Limits {
    double speed = 0, vertical = 0, acceleration = 0, step = 0, tolerance = 1;
    U32 window = 1;
};
struct Action {
    Id rate = 0, cooldown = 0, reach = 0, sight = 0;
    U32 per_second = 0, burst = 0, ticks = 0, offset = UINT32_MAX;
    double distance = 0;
    bool position = false;
};
struct Policy {
    std::string json = "{}";
    Id leak = 0;
    U32 kick = 0, ban = 0, seconds = 0, keep = 30;
    std::unordered_map<Id, Rule> rules;
    std::unordered_map<Id, Limits> classes;
    std::unordered_map<Id, Action> actions;
    std::unordered_map<Id, std::map<U32, Action>> presses;
};
struct Check {
    std::string name;
    CheckKind kind{};
    Id count = 0;
};
struct Game {
    Id id;
    Authority::EventCheck fn;
    void* user;
    std::string profile;
    bool diagnosed = false;
};
struct ChunkSum {
    U32 version = 0, enabled = 0, count = 0, seen = 0;
    std::int64_t value = 0;
};
struct Column {
    Id type;
    U32 size;
    schema::Field field;
    std::unique_ptr<ecs::Query> query;
    std::unordered_map<Id, ChunkSum> chunks;
};
struct Ledger {
    Id check = 0;
    std::int64_t total = 0, booked = 0;
    std::vector<Column> columns;
};
bool whole(const Value& v, U32& n, U32 max = 1000000) {
    if (v.type() != Type::Int || v.as_uint() > max) return false;
    n = static_cast<U32>(v.as_uint());
    return true;
}
bool positive(const Value& v, double& n) {
    if (!v.is_number() || !(v.as_double() > 0 && v.as_double() <= 1e9)) return false;
    n = v.as_double();
    return true;
}
bool response(const Value& v, Response& r) {
    for (auto k : {Response::Log, Response::Correct, Response::Drop, Response::Kick, Response::BanTemporary})
        if (v.as_string() == response_name(k)) { r = k; return true; }
    return false;
}
double square(double x) { return x * x; }
double squared(Vec3 a, Vec3 b) {
    return square(double(a.x) - double(b.x)) + square(double(a.y) - double(b.y)) + square(double(a.z) - double(b.z));
}
double squared(const Vec3d& a, const Vec3d& b) { return square(a.x - b.x) + square(a.y - b.y) + square(a.z - b.z); }
bool clear(ecs::World& w, Vec3 a, Vec3 b) {
    const double d = squared(a, b);
    if (!std::isfinite(d)) return false;
    if (d == 0) return true;
    const auto length = static_cast<float>(std::sqrt(d));
    physics::Hit hit{};
    physics::QueryFilter filter{};
    filter.dynamics = filter.kinematics = false;
    return !physics::raycast(w, a, {(b.x-a.x)/length, (b.y-a.y)/length, (b.z-a.z)/length}, length, hit, filter);
}
Entity target(const ecs::World& w, Entity c) {
    const auto* t = w.get_read<NetCommandTarget>(c);
    return t ? Entity::from_id(t->target.id) : Entity{};
}
constexpr Id fraction_scale = 65536;
U32 decay(U32 score, Id ticks, Id leak, U32& fraction) {
    if (!leak) return score;
    if (ticks > Id(score) * fraction_scale / leak) { fraction = 0; return 0; }
    const Id lost = ticks * leak + fraction;
    if (lost / fraction_scale >= score) { fraction = 0; return 0; }
    fraction = static_cast<U32>(lost % fraction_scale);
    return score - static_cast<U32>(lost / fraction_scale);
}
const schema::Field* field(const schema::Type& type, std::string_view name) {
    for (const auto& f : type.fields) if (f.name == name && f.count == 1) return &f;
    return nullptr;
}
}

struct Authority::Impl {
    ServerReplication& server;
    ecs::World& w;
    U32 hz, generation = 1;
    Policy policy;
    std::unordered_map<Id, Check> checks;
    std::unordered_map<Id, std::vector<Game>> games;
    std::map<std::string, Ledger, std::less<>> ledgers;
    std::vector<Violation> stream;
    Id revision = UINT64_MAX, faults = 0;
    bool bindings_valid = true;
    ecs::Query driven, commanded;
    double track_time = 0;
    std::vector<std::pair<Entity, Entity>> agents;

    Impl(ServerReplication& s, U32 rate) : server(s), w(s.world()), hz(std::max(1u, rate)),
        driven(w, ecs::QueryDesc{{ecs::type_id<NetOwner>(), ecs::type_id<NetAutoCommandTarget>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}),
        commanded(w, ecs::QueryDesc{{ecs::type_id<NetCommandTarget>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false}) {}
    U32 now() const { return server.tick().value; }
    bool action(Authority& a, Entity c, const Action& row, Id type, bool commit, bool event = false);
};

Authority::Authority(ServerReplication& server, U32 hz) : impl_(std::make_unique<Impl>(server, hz)) {
    for (auto n : {"route", "range", "tick", "ownership", "flood"}) declare(std::string("protocol.") + n, CheckKind::Protocol);
    for (auto n : {"speed", "vertical", "acceleration"}) declare(std::string("movement.") + n, CheckKind::Movement);
    declare("teleport", CheckKind::Teleport);
    declare("report", CheckKind::Report);
}
Authority::~Authority() = default;
Id Authority::declare(std::string_view name, CheckKind kind) {
    if (name.empty() || name.size() > 192) return 0;
    const Id id = fnv1a64(name);
    auto [it, added] = impl_->checks.try_emplace(id);
    if (added) it->second = {std::string(name), kind};
    return it->second.kind == kind && it->second.name == name ? id : 0;
}

std::string_view response_name(Response r) {
    switch (r) {
    case Response::Log: return "log";
    case Response::Correct: return "correct";
    case Response::Drop: return "drop";
    case Response::Kick: return "kick";
    case Response::BanTemporary: return "ban_temporary";
    case Response::BanPermanent: return "ban_permanent";
    }
    return {};
}

bool Authority::set_policy(std::string_view json, std::string& error) {
    Value root;
    ParseError pe;
    if (json.size() > 262144 || !parse(json, root, pe) || root.type() != Type::Object) {
        error = "authority expects a JSON object: " + pe.message;
        return false;
    }
    Policy p;
    auto& x = *impl_;
    if (x.revision != schema::registration_revision()) begin();
    std::map<std::string, CheckKind> names;
    for (const auto& [key, obj] : root.as_object()) {
        error = "invalid authority." + key;
        if (key == "leak_per_second") {
            if (!obj.is_number() || !(obj.as_double() >= 0 && obj.as_double() <= 1e6)) return false;
            if (obj.as_double() > 0) p.leak = std::max<Id>(1, static_cast<Id>(obj.as_double() * 256 * fraction_scale / x.hz + 0.5));
        } else if (key == "ban_temporary_seconds") {
            if (!whole(obj, p.seconds, 604800) || !p.seconds) return false;
        } else if (key == "keep_days") {
            if (!whole(obj, p.keep, 3650) || !p.keep) return false;
        } else if (obj.type() != Type::Object) return false;
        else if (key == "thresholds") {
            for (const auto& [k, v] : obj.as_object()) {
                error += "." + k;
                U32 n = 0;
                if (!whole(v, n)) return false;
                if (k == "kick") p.kick = n * 256;
                else if (k == "ban_temporary") p.ban = n * 256;
                else if (k != "ban_permanent" || n) return false;
            }
        } else if (key == "classes") {
            for (const auto& [name, values] : obj.as_object()) {
                if (name.empty() || values.type() != Type::Object) return false;
                auto& row = p.classes[fnv1a64(name)];
                for (const auto& [k, v] : values.as_object()) {
                    error = "invalid authority.classes." + name + "." + k;
                    if (k == "window_ticks") {
                        if (!whole(v, row.window, 3600) || !row.window) return false;
                    } else if (!(k == "max_speed" ? positive(v, row.speed) : k == "max_vertical_speed" ? positive(v, row.vertical) :
                                 k == "max_acceleration" ? positive(v, row.acceleration) : k == "max_step" ? positive(v, row.step) :
                                 k == "tolerance" && positive(v, row.tolerance))) return false;
                }
            }
        } else if (key == "checks") {
            for (const auto& [name, values] : obj.as_object()) {
                error = "invalid authority.checks." + name;
                if (values.type() != Type::Object || name.empty() || name.size() > 192) return false;
                const Id id = fnv1a64(name);
                auto& rule = p.rules[id];
                const auto dot = name.find('.');
                const auto prefix = name.substr(0, dot);
                const std::string suffix = dot == name.npos ? "" : name.substr(dot + 1);
                const schema::Type* type = schema::find_type(suffix);
                Action* action = nullptr;
                if (prefix == "rate" || prefix == "cooldown" || prefix == "reach") {
                    if (type && (type->is_event || type->is_component)) action = &p.actions[type->hash];
                    else if (prefix != "reach" && suffix.rfind('.') != suffix.npos) {
                        const auto split = suffix.rfind('.');
                        type = schema::find_type(suffix.substr(0, split));
                        if (!type) return false;
                        const auto* f = field(*type, suffix.substr(split + 1));
                        if (!f || f->type != fnv1a64("InputPress")) return false;
                        action = &p.presses[type->hash][f->offset];
                    } else return false;
                    if (prefix == "rate") { names[name] = CheckKind::Rate; action->rate = id; }
                    if (prefix == "cooldown") { names[name] = CheckKind::Cooldown; action->cooldown = id; }
                    if (prefix == "reach") { names[name] = CheckKind::Reach; action->reach = id; }
                } else if (prefix == "provider" && !suffix.empty()) names[name] = CheckKind::Provider;
                else if (prefix == "ledger" && x.ledgers.contains(suffix)) names[name] = CheckKind::Ledger;
                else if (!x.checks.contains(id) || name == "report") return false;
                for (const auto& [k, v] : values.as_object()) {
                    error = "invalid authority.checks." + name + "." + k;
                    if (k == "respond") { if (!response(v, rule.response)) return false; }
                    else if (k == "weight") { if (!whole(v, rule.weight)) return false; }
                    else if (prefix == "rate" && k == "per_second") { if (!whole(v, action->per_second)) return false; }
                    else if (prefix == "rate" && k == "burst") { if (!whole(v, action->burst, 65535)) return false; }
                    else if (prefix == "cooldown" && k == "ticks") { if (!whole(v, action->ticks)) return false; }
                    else if (prefix == "reach" && k == "reach") { if (!positive(v, action->distance)) return false; }
                    else if (prefix == "reach" && k == "line_of_sight" && v.type() == Type::Bool) {
                        if (v.as_bool()) action->sight = fnv1a64("line_of_sight." + suffix);
                    } else if (prefix == "reach" && k == "target") {
                        const auto* f = field(*type, v.as_string());
                        if (!f || (f->kind != schema::Kind::EntityRef && f->kind != schema::Kind::Vec3)) return false;
                        action->offset = f->offset;
                        action->position = f->kind == schema::Kind::Vec3;
                    } else return false;
                }
                if (prefix == "rate" && (!action->per_second || !action->burst)) return false;
                if (prefix == "cooldown" && !action->ticks) return false;
                if (prefix == "reach") {
                    if (action->distance == 0 || action->offset == UINT32_MAX) return false;
                    if (action->sight) {
                        names["line_of_sight." + suffix] = CheckKind::LineOfSight;
                        p.rules[action->sight] = rule;
                    }
                }
            }
        } else if (key != "providers") return false;
    }
    if (p.ban && !p.seconds) { error = "missing ban_temporary_seconds"; return false; }
    for (const auto& [id, r] : p.rules)
        if (r.response == Response::BanTemporary && !p.seconds) { error = "missing ban_temporary_seconds"; return false; }
    for (const auto& [name, kind] : names) if (!declare(name, kind)) { error = "conflicting check " + name; return false; }
    if (!x.server.protection().configure(json, error)) return false;
    p.json = write_line(root);
    x.policy = std::move(p);
    x.bindings_valid = true;
    ++x.generation;
    error.clear();
    return true;
}
std::string_view Authority::policy() const { return impl_->policy.json; }
U32 Authority::keep_days() const { return impl_->policy.keep; }
U32 Authority::ban_seconds() const { return impl_->policy.seconds; }
std::span<const Violation> Authority::this_tick() const noexcept { return impl_->stream; }
U32 Authority::score(Entity c) const {
    const auto* a = impl_->w.get_read<NetAuthority>(c);
    if (!a) return 0;
    auto fraction = a->fraction;
    return decay(a->score, impl_->now() - a->last_tick, impl_->policy.leak, fraction);
}
U32 Authority::offline_score(U32 value, Id seconds) const {
    U32 fraction = 0;
    return decay(value, std::min<Id>(seconds, UINT32_MAX) * impl_->hz, impl_->policy.leak, fraction);
}

Response Authority::report(Entity c, Id check, double measured, double limit, Id detail, Response fallback, std::string_view text) {
    auto& x = *impl_;
    auto it = x.checks.find(check);
    if (it == x.checks.end()) return Response::Drop;
    auto& def = it->second;
    ++def.count;
    auto& p = x.policy;
    auto row = p.rules.find(check);
    if (row == p.rules.end() && def.kind == CheckKind::Provider) {
        const auto split = def.name.rfind('.');
        if (split > 8 && split != std::string::npos) row = p.rules.find(fnv1a64(std::string_view(def.name).substr(0, split)));
    }
    const Rule r = row != p.rules.end() ? row->second : Rule{std::min(fallback, Response::BanTemporary), 0};
    Violation v;
    v.kind = def.kind;
    v.check = check;
    v.name = def.name;
    v.text = text.substr(0, 256);
    v.tick = x.now();
    v.weight = r.weight;
    v.detail = detail;
    v.limit = std::isfinite(limit) ? limit : 0;
    v.measured = std::isfinite(measured) ? measured : 0;
    v.response = r.response;
    v.server = !c.id();
    if (c.id() && x.w.alive(c)) {
        if (const auto* n = x.w.get_read<NetConnectionId>(c)) v.connection = static_cast<U32>(n->value);
        if (const auto* a = x.w.get_read<NetAccount>(c)) { v.account = a->account; v.character = a->character; }
        else if (const auto* t = x.w.get_read<NetTicket>(c)) { v.account = t->account; v.character = t->character; }
        if (const auto* g = x.w.get_read<NetGhost>(target(x.w, c))) v.entity = static_cast<Id>(g->id);
        if (auto* a = x.w.get<NetAuthority>(c)) {
            ++a->violations;
            if (v.kind != CheckKind::Report) {
                const auto current = decay(a->score, v.tick - a->last_tick, p.leak, a->fraction);
                a->score = static_cast<U32>(std::min<Id>(UINT32_MAX, Id(current) + Id(r.weight) * 256));
                // a command tick outside the window is a client clock to resync, never a flood
                if (v.kind == CheckKind::Protocol && row == p.rules.end() && check != fnv1a64("protocol.tick")) {
                    if (!a->refusals || v.tick - a->protocol_start >= x.hz) {
                        a->protocol_start = v.tick;
                        a->refusals = 0;
                    }
                    if (++a->refusals > x.server.config().max_invalid_per_second) v.response = std::max(v.response, Response::Kick);
                }
                a->last_tick = v.tick;
                if (p.kick && a->score >= p.kick) v.response = std::max(Response::Kick, v.response);
                if (p.ban && a->score >= p.ban) v.response = Response::BanTemporary;
                if (v.response >= Response::Kick) ++a->kicks;
            }
            v.score = score(c);
        }
    }
    if (v.response == Response::BanTemporary && (!p.seconds || !v.account)) v.response = Response::Kick;
    x.stream.push_back(std::move(v));
    return x.stream.back().response;
}
bool Authority::report_player(Entity reporter, Entity subject, Id category, std::string_view text) {
    auto& w = impl_->w;
    const auto* from = w.get_read<NetConnectionId>(reporter);
    if (!from || !w.get_read<NetConnectionId>(subject) || text.size() > 256) return false;
    report(subject, fnv1a64("report"), from->value, 0, category, Response::Log, text);
    return true;
}
std::string violation_json(const Violation& v) {
    return write_line(Object{{"account", Value::unsigned_literal(v.account)}, {"character", Value::unsigned_literal(v.character)},
        {"entity", v.entity}, {"connection", Id(v.connection)}, {"check", v.name}, {"kind", int(v.kind)}, {"tick", Id(v.tick)},
        {"measured", v.measured}, {"limit", v.limit}, {"weight", Id(v.weight)}, {"score", Id(v.score)}, {"response", response_name(v.response)},
        {"detail", Value::unsigned_literal(v.detail)}, {"text", v.text}});
}
std::string Authority::snapshot() const {
    Object counters, scores;
    std::map<std::string, Id> ordered;
    for (const auto& [key, c] : impl_->checks) ordered[c.name] = c.count;
    for (const auto& [name, n] : ordered) counters.emplace_back(name, n);
    for (auto c : impl_->server.connections())
        if (const auto* id = impl_->w.get_read<NetConnectionId>(c)) scores.emplace_back(std::to_string(id->value), Id(score(c)));
    Value policy_value;
    ParseError pe;
    parse(policy(), policy_value, pe);
    Value providers;
    parse(impl_->server.protection().snapshot(), providers, pe);
    return write_line(Object{{"check_faults", impl_->faults}, {"bindings_valid", impl_->bindings_valid}, {"providers", std::move(providers)}, {"policy", std::move(policy_value)}, {"counts", std::move(counters)}, {"scores", std::move(scores)}});
}

bool CheckContext::position_at(Entity e, Vec3& out) const {
    return server.world().alive(e) && server.lag().position(view_tick, e, out);
}
double CheckContext::distance(Entity a, Entity b) const {
    Vec3 p{}, q{};
    return position_at(a, p) && position_at(b, q) ? std::sqrt(squared(p, q)) : std::numeric_limits<double>::infinity();
}
bool CheckContext::line_of_sight(Entity a, Entity b) const {
    Vec3 p{}, q{};
    return position_at(a, p) && position_at(b, q) && clear(server.world(), p, q);
}
bool Authority::check_event(Id type, Id check, EventCheck fn, void* user) {
    if (!impl_->checks.contains(check) || !schema::find_type(type)) return false;
    auto& rows = impl_->games[type];
    std::erase_if(rows, [check](const Game& g) { return g.id == check; });
    if (fn) rows.push_back({check, fn, user, "authority.check." + impl_->checks.at(check).name});
    return true;
}
U32 Authority::target_offset(Id type) const {
    if (!impl_->bindings_valid) return UINT32_MAX;
    const auto& rows = impl_->policy.actions;
    const auto it = rows.find(type);
    return it != rows.end() && !it->second.position ? it->second.offset : UINT32_MAX;
}

bool Authority::Impl::action(Authority& a, Entity c, const Action& row, Id type, bool commit, bool event) {
    if (!row.rate && !row.cooldown) return true;
    auto* state = w.get<NetAuthority>(c);
    if (!state) return false;
    auto& buckets = state->buckets;
    if (state->generation != generation) {
        buckets.clear();
        state->generation = generation;
    }
    const Id key = row.rate ? row.rate : row.cooldown;
    const U32 capacity = static_cast<U32>(std::min<Id>(UINT32_MAX, Id(row.burst) * hz));
    auto it = std::find_if(buckets.begin(), buckets.end(), [key](const auto& b) { return b.action == key; });
    if (it == buckets.end()) {
        buckets.push_back(AuthorityBucket{key, capacity, now(), 0});
        it = &buckets.back();
    }
    if (row.rate) {
        it->tokens = static_cast<U32>(std::min<Id>(capacity, it->tokens + Id(now() - it->updated) * row.per_second));
        it->updated = now();
        if (it->tokens < hz && !commit && a.report(c, row.rate, row.burst + 1, row.burst, type) != Response::Log) return false;
    }
    const auto elapsed = NetTick{it->accepted}.newer_than(server.tick()) ? 0u : now() - it->accepted;
    const U32 slack = event && row.ticks > 1 ? 1u : 0u;
    const bool early = row.cooldown && it->accepted && elapsed < row.ticks;
    if (early && row.ticks - elapsed > slack && !commit &&
        a.report(c, row.cooldown, elapsed, row.ticks, type) != Response::Log) return false;
    if (commit) {
        it->accepted = early && row.ticks - elapsed <= slack ? tick_at(it->accepted + row.ticks).value : now();
        if (it->tokens >= hz) it->tokens -= hz;
    }
    return true;
}
void Authority::presses(Entity c, const schema::Type& type, void* value) {
    auto& x = *impl_;
    const auto it = x.policy.presses.find(type.hash);
    if (it == x.policy.presses.end()) return;
    if (!x.bindings_valid) {
        for (const auto& f : type.fields)
            if (f.type == fnv1a64("InputPress")) std::memset(static_cast<std::byte*>(value) + f.offset, 0, sizeof(InputPress));
        return;
    }
    for (const auto& [offset, row] : it->second) {
        auto* press = reinterpret_cast<InputPress*>(static_cast<std::byte*>(value) + offset);
        U32 accepted = 0;
        for (U32 n = 0; n < press->count; ++n) {
            if (!x.action(*this, c, row, type.hash, false)) break;
            if (x.action(*this, c, row, type.hash, true)) ++accepted;
        }
        press->count = accepted;
    }
}
bool Authority::event(Entity c, const schema::Type& type, const void* value) {
    auto& x = *impl_;
    const auto it = x.policy.actions.find(type.hash);
    if (!x.bindings_valid && it != x.policy.actions.end()) return false;
    const auto game = x.games.find(type.hash);
    if (it == x.policy.actions.end() && game == x.games.end()) return true;
    const auto sender = target(x.w, c);
    const auto tick = x.server.tick();
    const CheckContext ctx{x.server, c, sender, tick, x.server.lag().view_tick(x.w, sender, tick)};
    const auto* data = static_cast<const std::byte*>(value);
    if (it != x.policy.actions.end()) {
        const auto& row = it->second;
        if (!x.action(*this, c, row, type.hash, false, true)) return false;
        if (row.reach) {
            Vec3 from{}, to{};
            bool found = ctx.position_at(sender, from);
            if (row.position) std::memcpy(&to, data + row.offset, sizeof to);
            else {
                schema::EntityRef ref{};
                std::memcpy(&ref, data + row.offset, sizeof ref);
                found = found && ctx.position_at(Entity::from_id(ref.id), to);
            }
            if (!found) return false;
            const double d = squared(from, to);
            if (!(d <= square(row.distance)) && report(c, row.reach, std::sqrt(d), row.distance, type.hash) != Response::Log) return false;
            if (row.sight && !clear(x.w, from, to) && report(c, row.sight, 0, 1, type.hash) != Response::Log) return false;
        }
    }
    if (game != x.games.end()) {
        for (auto& g : game->second) {
            JAGE_PROFILE_ZONE(g.profile, "net");
            CheckResult out;
            if (!g.fn(g.user, ctx, {data, type.size}, out)) {
                if (out.fault) {
                    ++x.faults;
                    if (!g.diagnosed) core::emit(core::Severity::Error, "replication", g.profile + " failed in game code");
                    g.diagnosed = true;
                } else report(c, g.id, out.measured, out.limit, type.hash);
                return false;
            }
        }
    }
    return it == x.policy.actions.end() || x.action(*this, c, it->second, type.hash, true, true);
}

void Authority::allow(Entity e, CheckKind kind, U32 ticks) {
    auto& x = *impl_;
    if (!x.w.alive(e) || !ticks || ticks > INT32_MAX || (kind != CheckKind::Teleport && kind != CheckKind::Movement)) return;
    if (!x.w.get_read<AuthorityTrack>(e)) x.w.add(e, ecs::type_id<AuthorityTrack>());
    if (auto* t = x.w.get<AuthorityTrack>(e)) {
        auto& until = kind == CheckKind::Teleport ? t->teleport_until : t->movement_until;
        until = tick_at(x.now() + ticks - 1).value;
    }
}

double Authority::track_ns() const { return impl_->track_time; }
void Authority::track() {
    auto& x = *impl_;
    x.track_time = 0;
    if (x.policy.classes.empty()) return;
    const auto start = platform::monotonic_ns();
    JAGE_PROFILE_ZONE("net.authority.track", "net");
    auto& w = x.w;
    auto& agents = x.agents;
    agents.clear();
    const auto fallback = x.policy.classes.find(fnv1a64("default"));
    const bool geodetic = x.server.world_space() == scene::WorldSpace::Geodetic;
    auto measure = [&](Entity e, Entity c, const AuthorityClass* cls, AuthorityTrack* t, const scene::Transform* tr, Id parent) {
        auto it = cls ? x.policy.classes.find(cls->class_hash) : fallback;
        if (it == x.policy.classes.end()) it = fallback;
        if (it == x.policy.classes.end()) return;
        const auto& lim = it->second;
        scene::WorldPosition at{{double(tr->position.x), double(tr->position.y), double(tr->position.z)},
                                {double(tr->rotation.x), double(tr->rotation.y), double(tr->rotation.z), double(tr->rotation.w)}};
        if (parent == 0) (void)scene::root_place(w, e, at);
        const Vec3d pos = at.ecef;
        const auto anchor = [&] {
            t->anchor = pos;
            t->anchor_rotation = at.rotation;
            t->has_velocity = false;
            t->anchor_tick = x.now();
            t->generation = x.generation;
            t->parent = parent;
        };
        const auto allowed = [&](U32& end) {
            if (end && !x.server.tick().newer_than(NetTick{end})) return true;
            end = 0;
            return false;
        };
        const U32 elapsed = x.now() - t->anchor_tick;
        const auto exceeds = [&](std::string_view name, double d2, double limit) {
            if (!(limit > 0) || d2 <= square(limit)) return false;
            const Response r = report(c, fnv1a64(name), std::sqrt(d2), limit);
            if (const auto* g = w.get_read<NetGhost>(e)) x.stream.back().entity = static_cast<Id>(g->id);
            return r != Response::Log;
        };
        bool correct = false;
        const bool resumed = x.now() - t->measured != 1 || t->commander != c.id();
        t->measured = x.now();
        t->commander = c.id();
        if (resumed || !t->anchor_tick || t->generation != x.generation || parent != t->parent || allowed(t->teleport_until)) {
            anchor();
            t->velocity = {};
        } else if (exceeds("teleport", squared(pos, t->last), lim.step)) correct = true;
        else if (allowed(t->movement_until)) {
            anchor();
            t->velocity = {};
        } else if (elapsed >= lim.window) {
            const double inv = double(x.hz) / elapsed;
            Vec3d v{(pos.x - t->anchor.x) * inv, (pos.y - t->anchor.y) * inv, (pos.z - t->anchor.z) * inv};
            if (geodetic && parent == 0) v = core::geo::mul(core::geo::engine_rotation(core::geo::enu_frame_at(t->anchor)), v);  // y is up where it stands
            const auto* bonus = w.get_read<CharacterBonus>(e);
            const double scale = bonus ? std::clamp(1.0 + double(bonus->speed), 0.0, 100.0) : 1;
            const double accel = (square(v.x - t->velocity.x) + square(v.z - t->velocity.z)) * square(inv);
            correct = (lim.speed > 0 && exceeds("movement.speed", square(v.x) + square(v.z), std::max(1e-12, lim.speed * scale * lim.tolerance))) ||
                      exceeds("movement.vertical", square(v.y), lim.vertical * lim.tolerance) ||
                      (t->has_velocity && exceeds("movement.acceleration", accel, lim.acceleration * lim.tolerance));
            if (correct) {
                t->last = t->anchor;
                t->rotation = t->anchor_rotation;
            } else {
                anchor();
                t->velocity = v;
                t->has_velocity = true;
            }
        }
        if (correct) {
            if (parent == 0) {
                (void)scene::place_root(w, e, {t->last, t->rotation});
            } else if (auto* restore = w.get<scene::Transform>(e)) {
                restore->position = {static_cast<float>(t->last.x), static_cast<float>(t->last.y), static_cast<float>(t->last.z)};
                restore->rotation = {static_cast<float>(t->rotation.x), static_cast<float>(t->rotation.y), static_cast<float>(t->rotation.z), static_cast<float>(t->rotation.w)};
            }
            if (auto* m = w.get<physics::CharacterMotor>(e)) {
                m->velocity = m->planar_velocity = {};
                m->vertical_velocity = 0;
                m->carrier = {};
                m->carried_velocity = {};
                m->ground = {};  // its place on the ground would carry it back to where it was
                m->ground_local = {};
            }
            t->velocity = {};
            t->has_velocity = false;
            t->anchor_rotation = t->rotation;
            t->anchor = t->last;
            t->anchor_tick = x.now();
        } else {
            t->last = pos;
            t->rotation = at.rotation;
        }
    };
    x.driven.each_chunk([&](ecs::ChunkView& v) {
        const auto owners = v.get_read<NetOwner>();
        const auto enabled = v.get_read<NetAutoCommandTarget>();
        const auto ids = v.entities();
        const auto transforms = v.get_read<scene::Transform>();
        auto* tracks = static_cast<AuthorityTrack*>(v.column(ecs::type_id<AuthorityTrack>()));
        const auto* classes = static_cast<const AuthorityClass*>(v.column_read(ecs::type_id<AuthorityClass>()));
        const auto* parents = static_cast<const ecs::Parent*>(v.column_read(ecs::type_id<ecs::Parent>()));
        for (U32 i = 0; i < v.count; ++i) {
            if (!v.enabled(i) || !owners[i].connection || !enabled[i].enabled) continue;
            const auto c = x.server.connection(owners[i].connection);
            if (!c.id()) continue;
            if (tracks) measure(ids[i], c, classes ? classes + i : nullptr, tracks + i, &transforms[i], parents ? parents[i].entity.id : 0);
            else agents.emplace_back(ids[i], c);
        }
    });
    x.commanded.each_chunk([&](ecs::ChunkView& v) {
        const auto targets = v.get_read<NetCommandTarget>();
        const auto ids = v.get_read<NetConnectionId>();
        for (U32 i = 0; i < v.count; ++i) {
            if (!targets[i].target.id || !v.enabled(i)) continue;
            const auto e = Entity::from_id(targets[i].target.id);
            if (!w.alive(e) || !w.enabled(e) || !w.get_read<scene::Transform>(e)) continue;
            if (const auto* owner = w.get_read<NetOwner>(e); owner && owner->connection) {
                if (owner->connection != ids[i].value) continue;
                if (const auto* a = w.get_read<NetAutoCommandTarget>(e); a && a->enabled) continue;
            }
            agents.emplace_back(e, v.entities()[i]);
        }
    });
    for (const auto& [e, c] : agents) {
        if (!w.get_read<AuthorityTrack>(e)) w.add(e, ecs::type_id<AuthorityTrack>());
        if (auto* t = w.get<AuthorityTrack>(e))
            measure(e, c, w.get_read<AuthorityClass>(e), t, w.get_read<scene::Transform>(e), ecs::parent_of(w, e).id());
    }
    x.track_time = static_cast<double>(platform::monotonic_ns() - start);
}

namespace {
std::int64_t plus(std::int64_t a, std::int64_t b) {
    if (b > 0 && a > INT64_MAX - b) return INT64_MAX;
    if (b < 0 && a < INT64_MIN - b) return INT64_MIN;
    return a + b;
}
template<class T> std::int64_t integer(const std::byte* ptr) {
    T value;
    std::memcpy(&value, ptr, sizeof value);
    return static_cast<std::int64_t>(value);
}
std::int64_t balance(const void* ptr, const schema::Field& f) {
    const auto* at = static_cast<const std::byte*>(ptr) + f.offset;
    using K = schema::Kind;
    switch (f.kind) {
    case K::I8: return integer<std::int8_t>(at);
    case K::I16: return integer<std::int16_t>(at);
    case K::I32: return integer<std::int32_t>(at);
    case K::I64: return integer<std::int64_t>(at);
    case K::U8: return integer<std::uint8_t>(at);
    case K::U16: return integer<std::uint16_t>(at);
    case K::U32: return integer<U32>(at);
    default: return 0;
    }
}
}
void Authority::begin() {
    auto& x = *impl_;
    x.stream.clear();
    if (x.revision == schema::registration_revision()) return;
    x.revision = schema::registration_revision();
    x.ledgers.clear();
    for (const auto* t : schema::types()) {
        if (!t->is_component) continue;
        for (const auto& f : t->fields) {
            if (f.ledger.empty()) continue;
            const std::string name(f.ledger);
            auto& ledger = x.ledgers[name];
            ledger.check = declare("ledger." + name, CheckKind::Ledger);
            ecs::QueryDesc q{{t->hash}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true};
            ledger.columns.push_back({t->hash, t->size, f, std::make_unique<ecs::Query>(x.w, q), {}});
        }
    }
    for (auto& [name, l] : x.ledgers) l.check = 0;
    audit();
    for (auto& [name, l] : x.ledgers) l.check = fnv1a64("ledger." + name);
    if (!x.policy.actions.empty() || !x.policy.presses.empty()) {
        std::string error;
        if (!set_policy(x.policy.json, error)) {
            x.bindings_valid = false;
            core::emit(core::Severity::Error, "replication", "authority policy no longer matches the schema: " + error);
        }
    }
}
bool Authority::mint(std::string_view name, std::int64_t amount) {
    const auto it = impl_->ledgers.find(name);
    if (amount < 0 || it == impl_->ledgers.end() || it->second.booked > INT64_MAX - amount) return false;
    it->second.booked += amount;
    return true;
}
bool Authority::burn(std::string_view name, std::int64_t amount) {
    const auto it = impl_->ledgers.find(name);
    if (amount < 0 || it == impl_->ledgers.end() || it->second.booked < INT64_MIN + amount) return false;
    it->second.booked -= amount;
    return true;
}
void Authority::book(Entity e, bool arrival) {
    for (auto& [name, l] : impl_->ledgers)
        for (const auto& col : l.columns)
            if (const auto* v = impl_->w.get_read(e, col.type)) {
                const auto n = balance(v, col.field);
                l.booked = plus(l.booked, arrival ? n : (n == INT64_MIN ? INT64_MAX : -n));
            }
}
void Authority::audit() {
    auto& x = *impl_;
    for (auto& [name, l] : x.ledgers) {
        std::int64_t total = 0;
        for (auto& col : l.columns) {
            col.query->each_chunk([&](ecs::ChunkView& v) {
                auto& s = col.chunks[v.chunk_serial()];
                const U32 version = v.change_version(col.type);
                if (!s.seen || s.version != version || version == x.w.tick() || s.enabled != v.enabled_version() || s.count != v.count) {
                    s = {version, v.enabled_version(), v.count, x.now(), 0};
                    const auto* p = static_cast<const std::byte*>(v.column_read(col.type));
                    for (U32 i = 0; i < v.count; ++i) s.value = plus(s.value, balance(p + i * col.size, col.field));
                }
                s.seen = x.now();
                total = plus(total, s.value);
            });
            std::erase_if(col.chunks, [&](const auto& kv) { return kv.second.seen != x.now(); });
        }
        const auto expected = plus(l.total, l.booked);
        if (l.check && total != expected) {
            const auto events = x.server.received();
            report({}, l.check, static_cast<double>(total), static_cast<double>(expected), events.empty() ? 0 : events.front().type);
            core::emit(core::Severity::Error, "replication", "unbooked change in ledger " + name);
        }
        l.booked = 0;
        l.total = total;
    }
}
}
using jage::replication::AuthorityBucket;
using jage::replication::AuthorityClass;
using jage::replication::AuthorityTrack;
using jage::replication::NetAuthority;

JAGE_STRUCT_IMPL(AuthorityBucket, 1) {
    JAGE_FIELD(action);
    JAGE_FIELD(tokens);
    JAGE_FIELD(updated);
    JAGE_FIELD(accepted);
}
JAGE_COMPONENT_IMPL(NetAuthority, 1) {
    b.not_saved();
    JAGE_FIELD(score).read_only().doc("violation score in units of 1/256 point at last_tick");
    JAGE_FIELD(fraction).hidden();
    JAGE_FIELD(protocol_start).hidden();
    JAGE_FIELD(refusals).hidden();
    JAGE_FIELD(last_tick).read_only();
    JAGE_FIELD(kicks).read_only();
    JAGE_FIELD(violations).read_only();
    JAGE_FIELD(generation).hidden();
    JAGE_FIELD(buckets).read_only();
}
JAGE_COMPONENT_IMPL(AuthorityClass, 1) {
    JAGE_FIELD(class_hash).doc("name hash of the server movement class");
}
JAGE_COMPONENT_IMPL(AuthorityTrack, 1) {
    b.not_saved();
    JAGE_FIELD(anchor).read_only();
    JAGE_FIELD(velocity).read_only();
    JAGE_FIELD(last).read_only();
    JAGE_FIELD(rotation).read_only();
    JAGE_FIELD(anchor_rotation).read_only();
    JAGE_FIELD(measured).hidden();
    JAGE_FIELD(commander).hidden();
    JAGE_FIELD(has_velocity).hidden();
    JAGE_FIELD(anchor_tick).read_only();
    JAGE_FIELD(teleport_until).read_only();
    JAGE_FIELD(movement_until).read_only();
    JAGE_FIELD(generation).hidden();
    JAGE_FIELD(parent).hidden();
}
JAGE_FP_STRICT_END
