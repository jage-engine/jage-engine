#pragma once
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include "jage/ecs/ecs.hpp"
#include "jage/replication/components.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::replication {

class ServerReplication;
enum class CheckKind : std::uint8_t { Protocol, Movement, Teleport, Rate, Cooldown, Reach, LineOfSight, Ledger, Game, Provider, Report };
enum class Response : std::uint8_t { Log, Correct, Drop, Kick, BanTemporary, BanPermanent };

struct Violation {
    std::uint64_t account = 0, character = 0, entity = 0, check = 0, detail = 0;
    std::uint32_t connection = 0, tick = 0, weight = 0, score = 0;
    CheckKind kind{};
    Response response{};
    double measured = 0, limit = 0;
    std::string name, text;
    bool server = false;  // reported against no connection: the server's own record
};
struct AuthorityBucket {
    std::uint64_t action = 0;
    std::uint32_t tokens = 0, updated = 0, accepted = 0;
};
struct NetAuthority {
    std::uint32_t score = 0, last_tick = 0, kicks = 0, violations = 0, generation = 0;
    std::uint32_t fraction = 0, protocol_start = 0, refusals = 0;
    schema::Buffer<AuthorityBucket, 16> buckets;
};
struct AuthorityClass { std::uint64_t class_hash = 0; };
struct AuthorityTrack {
    // in the world's coordinates (scene::root_place), so no origin move reads as a jump; a parented agent's in its parent's
    schema::Vec3d anchor{}, velocity{};
    schema::Vec3d last{};
    schema::Quatd rotation{}, anchor_rotation{};
    std::uint64_t commander = 0;
    std::uint32_t measured = 0;
    bool has_velocity = false;
    std::uint32_t anchor_tick = 0, teleport_until = 0, movement_until = 0, generation = 0;
    std::uint64_t parent = 0;
};
struct CheckResult { double measured = 0, limit = 0; bool fault = false; };
struct CheckContext {
    ServerReplication& server;
    ecs::Entity connection{}, sender{};
    NetTick tick{}, view_tick{};
    bool position_at(ecs::Entity entity, schema::Vec3& out) const;
    double distance(ecs::Entity a, ecs::Entity b) const;
    bool line_of_sight(ecs::Entity a, ecs::Entity b) const;
};

class Authority {
public:
    explicit Authority(ServerReplication& server, std::uint32_t hz);
    ~Authority();
    std::uint64_t declare(std::string_view name, CheckKind kind);
    using EventCheck = bool (*)(void*, const CheckContext&, std::span<const std::byte>, CheckResult&);
    bool check_event(std::uint64_t type, std::uint64_t check, EventCheck fn, void* user);
    Response report(ecs::Entity connection, std::uint64_t check, double measured, double limit, std::uint64_t detail = 0,
                    Response fallback = Response::Log, std::string_view text = {});
    bool report_player(ecs::Entity reporter, ecs::Entity target, std::uint64_t category, std::string_view text);
    void allow(ecs::Entity agent, CheckKind kind, std::uint32_t ticks);
    bool set_policy(std::string_view json, std::string& error);
    std::string_view policy() const;
    std::uint32_t score(ecs::Entity connection) const;
    std::uint32_t offline_score(std::uint32_t score, std::uint64_t seconds) const;
    std::uint32_t ban_seconds() const;
    std::uint32_t keep_days() const;
    std::span<const Violation> this_tick() const noexcept;
    std::string snapshot() const;
    bool mint(std::string_view ledger, std::int64_t amount);
    bool burn(std::string_view ledger, std::int64_t amount);
    void book(ecs::Entity agent, bool arrival);

    void begin();
    void track();
    double track_ns() const;
    void audit();
    bool event(ecs::Entity connection, const schema::Type& type, const void* value);
    void presses(ecs::Entity connection, const schema::Type& type, void* value);
    std::uint32_t target_offset(std::uint64_t type) const;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

std::string violation_json(const Violation& v);
std::string_view response_name(Response response);
}
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AuthorityBucket, "AuthorityBucket");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::NetAuthority, "NetAuthority");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AuthorityClass, "AuthorityClass");
JAGE_SCHEMA_TRAITS_NAMED(jage::replication::AuthorityTrack, "AuthorityTrack");
JAGE_FP_STRICT_END
