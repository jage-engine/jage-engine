#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/animation/interaction.hpp"
#include "jage/animation/system.hpp"
#include "jage/animation/movement.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/top_down.hpp"
#include "jage/character/third_person.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/geo/geo.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/character.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/test/test.hpp"
#include "matching_rig.hpp"
#include "traversal_rig.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

struct WalkerWound { float depth = 0; };
JAGE_COMPONENT(WalkerWound, 1) { JAGE_FIELD(depth).predicted(); }

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;
constexpr float kDeckSpeed = 5;      // m/s along x
constexpr float kDeckTop = 0.5f;     // the box is 1 m high around its position
constexpr std::uint32_t kShoveEvery = 75;
constexpr std::uint64_t kBlast = 0xA6;
constexpr std::uint32_t kRoundFrom = 250, kRoundTo = 290;  // the ticks in which a deck that turns round does
constexpr std::int32_t kStopAt = 240, kTurnAt = 390;  // a turning deck stands from tick 240 and goes back from tick 390

// The server's deck moves as a pure function of the tick; each connection's character stands on it, shoved now and then.
struct Deck {
    Session* session = nullptr;
    std::unique_ptr<ecs::Query> connections, decks, walkers;
    std::unordered_set<std::int32_t> crewed;
    bool deck = false;
    bool turns = false;
    float before = 0;  // the deck's x at the end of the tick before: the pose the server's last tick carried by
    std::uint32_t shoves = 0;
};

float deck_at(std::int32_t t, bool turns) {
    if (!turns || t <= kStopAt) return kDeckSpeed * static_cast<float>(t) / 30.0f;
    if (t <= kTurnAt) return kDeckSpeed * static_cast<float>(kStopAt) / 30.0f;
    return kDeckSpeed * static_cast<float>(kStopAt - (t - kTurnAt)) / 30.0f;
}

std::uint64_t ghost_type(std::string_view name) { return core::fnv1a64(name) & ~(std::uint64_t{1} << 63); }

void move(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<Deck*>(user);
    const float x = deck_at(static_cast<std::int32_t>(s.session->server()->tick().value), s.turns);
    s.decks->each_chunk([&](ecs::ChunkView& v) {
        auto tr = v.get<scene::Transform>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            s.before = tr[i].position.x;
            tr[i].position.x = x;
        }
    });
}

void crew(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Deck*>(user);
    ServerReplication* server = s.session->server();
    if (!s.deck) {
        const ecs::Entity d = server->spawn(ghost_type("carrier.deck"), 0);
        s.deck = w.alive(d);
    }
    std::vector<std::int32_t> fresh;
    s.connections->each_chunk([&](ecs::ChunkView& v) {
        const auto cs = v.get_read<NetConnection>();
        const auto ids = v.get_read<NetConnectionId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (cs[i].state == NetLinkState::Connected && w.has<NetInGame>(v.entities()[i]) && !s.crewed.contains(ids[i].value)) fresh.push_back(ids[i].value);
    });
    float deck_x = 0;
    s.decks->each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) deck_x = v.get_read<scene::Transform>()[0].position.x; });
    for (const std::int32_t id : fresh) {
        const ecs::Entity body = server->spawn(ghost_type("carrier.walker"), id);
        w.get<scene::Transform>(body)->position = {deck_x + 2.0f * static_cast<float>(id % 2) - 1.0f, kDeckTop, 0};
        s.crewed.insert(id);
    }
}

bool g_shoves = true;
void shove(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<Deck*>(user);
    const std::uint32_t t = s.session->server()->tick().value;
    if (!g_shoves || t < 150 || t % kShoveEvery != 0) return;
    ++s.shoves;
    s.walkers->each_chunk([&](ecs::ChunkView& v) {
        auto m = v.get<physics::CharacterMotor>();
        for (std::uint32_t i = 0; i < v.count; ++i) m[i].planar_velocity.z += (t / kShoveEvery) % 2 == 0 ? 2.5f : -2.5f;
    });
}

void add(Session& session, std::string_view name, sim::Group group, std::int32_t order, void (*fn)(ecs::World&, const sim::Tick&, void*), void* user) {
    sim::System sys;
    sys.name = name;
    sys.subsystem = "net";
    sys.group = group;
    sys.order = order;
    sys.main = fn;
    sys.user = user;
    (void)session.simulation().add(std::move(sys));
}

std::vector<std::unique_ptr<Deck>> g_decks;
bool g_rider_walks = true;

void install_deck(Session& session, bool turns, bool third_person = false, bool moves = false, bool feet = false) {
    ecs::World& w = session.world();
    const ecs::Entity deck = w.create<scene::Transform, physics::RigidBody, physics::Collider, NetCarrier>();
    w.get<physics::RigidBody>(deck)->motion = physics::MotionType::Kinematic;
    w.get<physics::Collider>(deck)->size = {12, 1, 12};
    const ecs::Entity walker = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand, NetAutoCommandTarget, NetOwner>();
    if (feet) {
        const auto floor = w.create<scene::Transform, physics::Collider>();
        w.get<scene::Transform>(floor)->position.y = -0.5f;
        w.get<physics::Collider>(floor)->size = {100, 1, 100};
        for (const auto t : {ecs::type_id<animation::Animator>(), ecs::type_id<animation::AnimatorState>(), ecs::type_id<animation::MotionMatcher>(),
                             ecs::type_id<animation::MotionMatchState>(), ecs::type_id<animation::FootPlacement>(), ecs::type_id<animation::FootLock>()})
            w.add(walker, t);
        w.get<animation::MotionMatcher>(walker)->database.id = matching_rig::kDatabase;
        w.get<animation::FootPlacement>(walker)->foot_height = 0;
        auto& lock = *w.get<animation::FootLock>(walker);
        lock.left_contact = lock.right_contact = 1;
    }
    if (third_person) {
        w.add(walker, ecs::type_id<character::ThirdPerson>());
        w.add(walker, ecs::type_id<character::ThirdPersonInput>());
        if (moves) w.add(walker, ecs::type_id<animation::MoveModifiers>());
        if (session.client()) add(session, "carrier.stance", sim::Group::Input, 0,
            [](ecs::World& world, const sim::Tick&, void*) {
                ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<character::ThirdPersonInput>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
                for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
                    *world.get<character::ThirdPersonInput>(e) = {true, true};
                    world.get<CharacterCommand>(e)->y = g_rider_walks ? 0.25f : 0.0f;
                }
            }, nullptr);
    }
    w.get<physics::CharacterMotor>(walker)->statics_only = false;
    const GhostConfig deck_config{.name = "carrier.deck", .mode = NetGhostMode::Interpolated};
    const GhostConfig walker_config{.name = "carrier.walker", .mode = NetGhostMode::OwnerPredicted};
    if (ServerReplication* sr = session.server()) {
        (void)sr->register_prefab(deck, deck_config);
        (void)sr->register_prefab(walker, walker_config);
        auto s = std::make_unique<Deck>();
        s->session = &session;
        s->turns = turns;
        s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
        s->decks = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetCarrier>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        add(session, "carrier.crew", sim::Group::Simulation, 0, &crew, s.get());
        add(session, "carrier.move", sim::Group::Simulation, 1, &move, s.get());
        add(session, "carrier.shove", sim::Group::Simulation, 2, &shove, s.get());
        g_decks.push_back(std::move(s));
    } else if (ClientReplication* cr = session.client()) {
        (void)cr->register_prefab(deck, deck_config);
        (void)cr->register_prefab(walker, walker_config);
        w.add(cr->connection(), ecs::type_id<NetInGame>());
    }
}

template <typename T> ecs::Entity first(ecs::World& w, bool owned) {
    ecs::Entity e{};
    std::vector<ecs::TypeId> all{ecs::type_id<T>(), ecs::type_id<NetGhost>()};
    if (owned) all.push_back(ecs::type_id<NetOwnedLocally>());
    ecs::Query q(w, ecs::QueryDesc{all, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
    return e;
}

// a client's view of another connection's character: the interpolated ghost it does not own
ecs::Entity theirs(ecs::World& w) {
    ecs::Entity e{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
    return e;
}

ecs::Entity owned_by(ecs::World& w, std::int32_t connection) {
    ecs::Entity e{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<NetOwner>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.get_read<NetOwner>()[i].connection == connection) e = v.entities()[i];
    });
    return e;
}

NetTick predicted_tick(ecs::World& w) {
    NetTick t{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0].server_tick; });
    return t;
}

// A static floor, an optional static shelf ahead, and one third-person walker per connection driven by the test's script.
struct Course {
    Session* session = nullptr;
    std::unique_ptr<ecs::Query> connections, walkers;
    std::unordered_set<std::int32_t> crewed;
    bool bonus = false, runs = false;
    std::uint32_t bonuses = 0;
};
std::vector<std::unique_ptr<Course>> g_courses;
float g_forward = 0;
float g_view = 0;  // degrees the view turns in a tick
std::uint32_t g_presses = 0;

void staff(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Course*>(user);
    std::vector<std::int32_t> fresh;
    s.connections->each_chunk([&](ecs::ChunkView& v) {
        const auto cs = v.get_read<NetConnection>();
        const auto ids = v.get_read<NetConnectionId>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (cs[i].state == NetLinkState::Connected && w.has<NetInGame>(v.entities()[i]) && !s.crewed.contains(ids[i].value)) fresh.push_back(ids[i].value);
    });
    for (const std::int32_t id : fresh) {
        const ecs::Entity body = s.session->server()->spawn(ghost_type("course.walker"), id);
        const schema::Vec3 at{2.0f * static_cast<float>(id % 2) - 1.0f, 0.05f, 0};
        w.get<scene::Transform>(body)->position = at;
        if (auto* placed = w.get<scene::WorldPosition>(body)) placed->ecef = scene::to_world(w, at);
        s.crewed.insert(id);
    }
}

// The server raises a walker's speed bonus once in the middle of a crossing or a run, under a turning view of a circle: the owner predicted none, so it corrects there.
void boost(ecs::World&, const sim::Tick&, void* user) {
    auto& s = *static_cast<Course*>(user);
    if (!s.bonus) return;
    s.walkers->each_chunk([&](ecs::ChunkView& v) {
        const auto states = v.get_read<character::ThirdPerson>();
        auto bonuses = v.get<CharacterBonus>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if ((s.runs ? std::hypot(states[i].velocity.x, states[i].velocity.z) > 3.9f && (g_view == 0 || states[i].wish_turn != 0)
                        : states[i].traversal != character::TraversalKind::None && (states[i].phase > 0.2f || states[i].traversal == character::TraversalKind::Region)) &&
                bonuses[i].speed == 0) {
                bonuses[i].speed = 0.5f;
                ++s.bonuses;
            }
    });
}

// What a walker's matcher holds after a tick, kept by the tick; a replay writes over the prediction.
struct Match {
    std::int32_t take = -1;
    animation::LoopTime time{};
    std::uint32_t tags = 0;
    std::array<animation::TrajectoryPoint, 3> path{};
    float yaw = 0, body_turn = 0;
    character::MovePhase move = character::MovePhase::Stand;
    float wish_turn = 0;
};
struct Matches {
    Session* session = nullptr;
    bool turns = false;  // the capsule turns to the wish and the body as its take does
    bool modifiers = false, bodies = false;
    std::int32_t owner = 0;
    std::map<std::uint32_t, Match> ticks;
};
void note_match(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Matches*>(user);
    const NetTick at = s.session->server() ? s.session->server()->tick() : predicted_tick(w);
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MotionMatchState>(), ecs::type_id<NetOwner>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
        if (s.session->server() ? w.get_read<NetOwner>(e)->connection != s.owner : !w.has<NetOwnedLocally>(e)) continue;
        const auto& state = *w.get_read<animation::MotionMatchState>(e);
        const auto& matcher = *w.get_read<animation::MotionMatcher>(e);
        const auto& body = *w.get_read<character::ThirdPerson>(e);
        Match m{state.clip_index, state.clip_time, matcher.tag_mask, {}, w.get_read<physics::CharacterMotor>(e)->yaw, body.body_turn, body.move, body.wish_turn};
        for (std::size_t i = 0; i < std::min<std::size_t>(3, matcher.trajectory.size()); ++i) m.path[i] = matcher.trajectory[i];
        s.ticks[at.value] = m;
    }
}

// Each client presses jump on one tick per scripted press, as a game's Input system does.
std::vector<std::unique_ptr<std::uint32_t>> g_pressed;
void drive(ecs::World& world, const sim::Tick&, void* user) {
    auto& pressed = *static_cast<std::uint32_t*>(user);
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CharacterCommand>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
        auto& command = *world.get<CharacterCommand>(e);
        command.y = g_forward;
        command.yaw += g_view;
        command.jump.count = g_presses - pressed;
    }
    pressed = g_presses;
}

// `placed`: the walkers, the floor and the shelf have a WorldPosition, for worlds with an origin.
void install_course(Session& session, bool shelf, bool bonus, bool clips = false, bool wall = false, Matches* matches = nullptr, float jumps = 0, NetGhostMode mode = NetGhostMode::OwnerPredicted,
                    bool placed = false) {
    ecs::World& w = session.world();
    const ecs::Entity floor = w.create<scene::Transform, physics::Collider>();
    w.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    w.get<physics::Collider>(floor)->size = {40, 1, 40};
    if (shelf) {
        const ecs::Entity box = w.create<scene::Transform, physics::Collider>();
        w.get<scene::Transform>(box)->position = {0, 0.655f, clips ? 2.1f : 2.5f};  // the clip's window stretches to a face 0.6 m ahead
        w.get<physics::Collider>(box)->size = {6, 1.31f, 3};
    }
    if (wall) {
        // both sides make the volumes in their own order: two overlap, of one priority
        const ecs::Entity box = w.create<scene::Transform, physics::Collider>();
        w.get<scene::Transform>(box)->position = {0, 2.5f, 2.5f};
        w.get<physics::Collider>(box)->size = {6, 5, 3};
        for (const bool near : {session.server() != nullptr, session.server() == nullptr}) {
            const ecs::Entity region = w.create<scene::Transform, character::CharacterVolume>();
            w.get<scene::Transform>(region)->position = {0, 2.5f, near ? 0.5f : 0.55f};
            *w.get<character::CharacterVolume>(region) = {character::CharacterVolumeMode::Climb, {6, 5, 1}, {}, 0, near ? 1.5f : 3.0f};
        }
    }
    const ecs::Entity walker = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand, CharacterBonus, character::ThirdPerson,
                                        character::ThirdPersonInput, NetAutoCommandTarget, NetOwner>();
    if (clips) {
        for (const ecs::TypeId t : {ecs::type_id<animation::Animator>(), ecs::type_id<animation::AnimatorState>(), ecs::type_id<animation::MotionWarp>(), ecs::type_id<animation::Traversal>(),
                                    ecs::type_id<animation::TraversalState>(), ecs::type_id<animation::Interactions>()})
            (void)w.add(walker, t);
        w.get<animation::Animator>(walker)->graph.id = traversal_rig::kGraph;
        w.get<animation::Animator>(walker)->avatar.id = traversal_rig::kAvatar;
    }
    if (matches) {
        for (const ecs::TypeId t : {ecs::type_id<animation::Animator>(), ecs::type_id<animation::AnimatorState>(), ecs::type_id<animation::MotionMatcher>(), ecs::type_id<animation::MotionMatchState>()})
            (void)w.add(walker, t);
        w.get<animation::MotionMatcher>(walker)->database.id = matching_rig::kDatabase;
        w.get<character::ThirdPerson>(walker)->movement_tags = matching_rig::kGround;
        w.get<character::ThirdPerson>(walker)->air_tags = matching_rig::kAir;
        if (jumps > 0) {
            auto& body = *w.get<character::ThirdPerson>(walker);
            body.land_tags = 64, body.heavy_land_tags = 128, body.heavy_land_speed = 6;
            w.get<physics::CharacterMotor>(walker)->jump_height = jumps;
        }
        if (matches->modifiers) (void)w.add(walker, ecs::type_id<animation::MoveModifiers>()), (void)w.add(walker, ecs::type_id<WalkerWound>());
        if (matches->bodies) (void)w.add(walker, ecs::type_id<animation::PhysicalAnimation>());
        if (matches->turns) {
            (void)w.add(walker, ecs::type_id<animation::CapsuleMotion>());
            w.get<animation::Animator>(walker)->apply_root_motion = true;
            w.get<physics::CharacterMotor>(walker)->facing = physics::MotorFacing::Wish;
            w.get<physics::CharacterMotor>(walker)->braking = 20, w.get<physics::CharacterMotor>(walker)->reversal = 13;
            auto& body = *w.get<character::ThirdPerson>(walker);
            body.turn_limit = 180, body.start_tags = 16, body.turn_tags = 32;
        }
        matches->session = &session;
        add(session, "course.note", sim::Group::Predicted, INT_MAX, &note_match, matches);
    }
    if (placed) {
        std::vector<ecs::Entity> roots;
        ecs::Query all(w, ecs::QueryDesc{{ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (auto& chunk : all.chunks()) roots.insert(roots.end(), chunk.entities().begin(), chunk.entities().end());
        for (const ecs::Entity e : roots) {
            const schema::Vec3 at = w.get_read<scene::Transform>(e)->position;
            (void)w.add(e, ecs::type_id<scene::WorldPosition>());
            w.get<scene::WorldPosition>(e)->ecef = scene::to_world(w, at);
        }
    }
    const GhostConfig config{.name = "course.walker", .mode = mode};
    if (ServerReplication* sr = session.server()) {
        (void)sr->register_prefab(walker, config);
        auto s = std::make_unique<Course>();
        s->session = &session;
        s->bonus = bonus;
        s->runs = matches != nullptr;
        s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
        s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<character::ThirdPerson>(), ecs::type_id<CharacterBonus>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        add(session, "course.staff", sim::Group::Simulation, 0, &staff, s.get());
        add(session, "course.boost", sim::Group::Simulation, 1, &boost, s.get());
        g_courses.push_back(std::move(s));
    } else if (ClientReplication* cr = session.client()) {
        (void)cr->register_prefab(walker, config);
        w.add(cr->connection(), ecs::type_id<NetInGame>());
        add(session, "course.drive", sim::Group::Input, 0, &drive, g_pressed.emplace_back(std::make_unique<std::uint32_t>(g_presses)).get());
    }
}

// A thing to hold and the system that reaches for it on the tick of a jump press, on the server and in every replay alike.
void install_grip(Session& session) {
    ecs::World& w = session.world();
    const ecs::Entity grip = w.create<scene::Transform, animation::InteractionTarget>();
    const GhostConfig config{.name = "course.grip", .mode = NetGhostMode::Interpolated};
    if (ServerReplication* sr = session.server()) (void)sr->register_prefab(grip, config);
    else if (ClientReplication* cr = session.client()) (void)cr->register_prefab(grip, config);
    add(session, "course.reach", sim::Group::Predicted, -1050, [](ecs::World& world, const sim::Tick&, void*) {
        ecs::Query grips(world, ecs::QueryDesc{{ecs::type_id<animation::InteractionTarget>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        ecs::Query walkers(world, ecs::QueryDesc{{ecs::type_id<animation::Interactions>(), ecs::type_id<CharacterCommand>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        ecs::Entity thing;
        for (auto& chunk : grips.chunks()) for (const auto e : chunk.entities()) thing = e;
        std::vector<ecs::Entity> reaching;
        for (auto& chunk : walkers.chunks()) for (const auto e : chunk.entities()) if (world.get_read<CharacterCommand>(e)->jump.count > 0) reaching.push_back(e);
        if (thing.valid()) for (const auto e : reaching) (void)animation::start_interaction(world, e, thing);
    }, nullptr);
}

schema::Vec3 minus(const schema::Vec3& a, const schema::Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float distance(const schema::Vec3& a, const schema::Vec3& b) {
    const schema::Vec3 d = minus(a, b);
    return std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
}

double distance(const schema::Vec3d& a, const schema::Vec3d& b) {
    const double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

// The pose the simulation holds of a ghost a frame draws between two steps.
scene::Transform simulated_pose(Session& client, ecs::Entity e) {
    scene::Transform t = *client.world().get_read<scene::Transform>(e);
    (void)client.client()->simulated_pose(e, t);
    return t;
}

void note_hash(ecs::World& w, const sim::Tick&, void* user) { static_cast<std::vector<std::uint64_t>*>(user)->push_back(ecs::world_hash(w)); }

struct Ride {
    std::uint64_t corrections = 0, shoves = 0, replayed = 0;
    float deck_gap = 1e9f, owner_gap = 1e9f, other_gap = 1e9f, other_deck_gap = 1e9f, height = 1e9f;
    bool alive = false, grounded = false;
};

// Both clients against the server now: each deck where the server's stood at the client's carry tick, client 0's character on it
// where the server's stands on the deck it was carried by, on client 0 (predicted) and on client 1 (interpolated).
Ride look(LocalHost& host, bool turns) {
    Ride r;
    ecs::World& sw = host.server().world();
    ecs::World& c0 = host.client(0).world();
    ecs::World& c1 = host.client(1).world();
    const std::int32_t owner = host.client(0).client()->connection_id();
    const ecs::Entity sd = first<NetCarrier>(sw, false), sc = owned_by(sw, owner);
    const ecs::Entity d0 = first<NetCarrier>(c0, false), mine = first<physics::CharacterMotor>(c0, true);
    const ecs::Entity d1 = first<NetCarrier>(c1, false), other = theirs(c1);
    r.alive = sw.alive(sd) && sw.alive(sc) && c0.alive(d0) && c0.alive(mine) && c1.alive(d1) && c1.alive(other);
    if (!r.alive || g_decks.empty()) return r;
    const schema::Vec3 deck{g_decks[0]->before, 0, 0};
    const schema::Vec3 on_server = minus(sw.get_read<scene::Transform>(sc)->position, deck);
    const scene::Transform simulated = simulated_pose(host.client(0), mine);
    const schema::Vec3 deck0 = simulated_pose(host.client(0), d0).position, deck1 = simulated_pose(host.client(1), d1).position;
    const NetTick t0 = predicted_tick(c0), t1 = predicted_tick(c1);
    r.deck_gap = std::fabs(deck0.x - deck_at(static_cast<std::int32_t>(t0.value) - 1, turns));
    r.other_deck_gap = std::fabs(deck1.x - deck_at(static_cast<std::int32_t>(t1.value) - 1, turns));
    r.owner_gap = distance(minus(simulated.position, deck0), on_server);
    r.other_gap = distance(minus(c1.get_read<scene::Transform>(other)->position, c1.get_read<scene::Transform>(d1)->position), on_server);
    r.height = std::max(std::fabs(sw.get_read<scene::Transform>(sc)->position.y - kDeckTop), std::fabs(simulated.position.y - kDeckTop));
    r.grounded = sw.get_read<physics::CharacterMotor>(sc)->grounded && c0.get_read<physics::CharacterMotor>(mine)->grounded;
    return r;
}

}  // namespace

JAGE_TEST(carrier, owner_and_observer_plant_the_same_feet_on_the_drawn_deck) {
    namespace an = animation;
    g_decks.clear();
    matching_rig::register_assets();
    const auto rig = matching_rig::biped();
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_deck(s, false, false, false, true); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    for (int i = 0; i < 180; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& peer = host.client(1).world();
    const auto mine = first<physics::CharacterMotor>(owner, true), other = theirs(peer);
    const auto a = first<NetCarrier>(owner, false), b = first<NetCarrier>(peer, false);
    if (!owner.alive(mine) || !peer.alive(other) || !owner.alive(a) || !peer.alive(b)) { check(false, "rider and carrier on both clients"); return; }
    check(owner.has<NetPredicted>(mine) && !peer.has<NetPredicted>(other), "one predicted and one interpolated rider");
    const auto feet = [&](ecs::World& world, ecs::Entity rider, ecs::Entity deck, std::array<schema::Vec3, 2>& places) {
        const auto local = an::last_pose(world, rider);
        if (local.size() != rig.size()) return false;
        an::Pose model;
        rig.to_model(local, model);
        const auto body = an::drawn_world(world, rider);
        const auto top = world.get_read<scene::Transform>(deck)->position;
        for (std::size_t i = 0; i < 2; ++i) {
            const auto foot = static_cast<std::size_t>(rig.find(i == 0 ? "LeftFoot" : "RightFoot"));
            places[i] = minus(body.transform_point(model[foot].t), top);
        }
        return true;
    };
    float off = 0, apart = 0;
    for (int i = 0; i < 60; ++i) {
        now += kFrame;
        host.update(now);
        std::array<schema::Vec3, 2> left{}, right{};
        if (!feet(owner, mine, a, left) || !feet(peer, other, b, right)) { check(false, "both clients draw the pose"); return; }
        for (std::size_t side = 0; side < 2; ++side) {
            off = std::max({off, std::abs(left[side].y - kDeckTop), std::abs(right[side].y - kDeckTop)});
            apart = std::max(apart, distance(left[side], right[side]));
        }
    }
    std::printf("    owner and observer, 60 pictures: %.3f mm above or below the deck, %.3f mm apart on it\n", static_cast<double>(off) * 1000, static_cast<double>(apart) * 1000);
    check(off < 0.005f && apart < 0.005f, "both clients plant each foot at the same place on their deck");
}

// A character stands on a deck moving at 5 m/s that the client interpolates, 100 ms round trip, shoved sideways every 2.5 s: the client
// carries it by the deck's pose at the tick before each predicted and replayed tick, as the server does, so only the shoves correct.
JAGE_TEST(carrier, a_character_on_a_moving_interpolated_deck_corrects_only_on_shoves) {
    g_decks.clear();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) { install_deck(s, false); };
    LocalHost host(o);
    net::SimProfile way;
    way.latency_ms = 50;
    (void)host.set_profile(0, way, way);
    auto run = [&](double seconds) {
        const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
        while (now < end) {
            now += kFrame;
            host.update(now);
        }
    };
    run(4);
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t corrections = client.stats().corrections, shoves = g_decks.empty() ? 0 : g_decks[0]->shoves;
    run(12);
    const std::uint64_t made = client.stats().corrections - corrections, pushed = g_decks.empty() ? 0 : g_decks[0]->shoves - shoves;
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const ecs::Entity sd = first<NetCarrier>(sw, false), sc = first<physics::CharacterMotor>(sw, false);
    const ecs::Entity cd = first<NetCarrier>(cw, false), cc = first<physics::CharacterMotor>(cw, true);
    check(sw.alive(sd) && sw.alive(sc) && cw.alive(cd) && cw.alive(cc), "the deck and the character on both ends");
    if (!sw.alive(sd) || !sw.alive(sc) || !cw.alive(cd) || !cw.alive(cc)) return;
    const scene::Transform cct = simulated_pose(host.client(0), cc);
    const scene::Transform& sct = *sw.get_read<scene::Transform>(sc);
    // the server's tick carried by the deck where the tick before left it; the client draws the deck at that pose
    const float on_server = sct.position.x - (g_decks.empty() ? 0.0f : g_decks[0]->before);
    const float on_client = cct.position.x - simulated_pose(host.client(0), cd).position.x;
    std::printf("    %llu corrections in 12 s with %llu shoves, %llu ticks replayed; on the deck at x %.4f (server) %.4f (client), height %.4f and %.4f\n",
                static_cast<unsigned long long>(made), static_cast<unsigned long long>(pushed), static_cast<unsigned long long>(client.stats().resimulated_ticks),
                static_cast<double>(on_server), static_cast<double>(on_client), static_cast<double>(sct.position.y), static_cast<double>(cct.position.y));
    check(pushed >= 4, "the server shoves the character");
    check(made <= pushed, "every correction is a shove");
    check(std::fabs(on_server - on_client) < 0.01f, "the client's character stands where the server's does on the deck");
    check(std::fabs(sct.position.y - kDeckTop) < 0.05f && std::fabs(cct.position.y - kDeckTop) < 0.05f, "on the deck, not fallen off");
    check(sw.get<physics::CharacterMotor>(sc)->grounded && cw.get_read<physics::CharacterMotor>(cc)->grounded, "standing on both ends");
}

// The deck goes at 5 m/s, stands from tick 240 and goes back from tick 390, shoves every 2.5 s, two clients. Without latency the deck's
// resting state goes once (acknowledged before the next send), so the newest two states a client holds are still moving ones.
JAGE_TEST(carrier, a_deck_that_stops_and_turns_back_carries_its_riders_on_every_client) {
    for (const double rtt : {0.0, 100.0}) {
        g_decks.clear();
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 2;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) { install_deck(s, true); };
        LocalHost host(o);
        net::SimProfile way;
        way.latency_ms = rtt / 2;
        for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
        auto run_to = [&](double seconds) {
            while (now < static_cast<std::int64_t>(seconds * 1e9)) {
                now += kFrame;
                host.update(now);
            }
        };
        run_to(4);
        ClientReplication& client = *host.client(0).client();
        const std::uint64_t corrections = client.stats().corrections, shoves = g_decks.empty() ? 0 : g_decks[0]->shoves;
        run_to(12.2);
        const Ride rest = look(host, true);
        run_to(17);
        const Ride back = look(host, true);
        const std::uint64_t made = client.stats().corrections - corrections, pushed = g_decks.empty() ? 0 : g_decks[0]->shoves - shoves;
        std::printf("    rtt %.0f ms: %llu corrections with %llu shoves, %llu ticks replayed; at rest deck %.4f %.4f m off, character on it %.4f m (owner) "
                    "%.4f m (other client) off; going back deck %.4f %.4f m, character %.4f m and %.4f m off\n",
                    rtt, static_cast<unsigned long long>(made), static_cast<unsigned long long>(pushed), static_cast<unsigned long long>(client.stats().resimulated_ticks),
                    static_cast<double>(rest.deck_gap), static_cast<double>(rest.other_deck_gap), static_cast<double>(rest.owner_gap), static_cast<double>(rest.other_gap),
                    static_cast<double>(back.deck_gap), static_cast<double>(back.other_deck_gap), static_cast<double>(back.owner_gap), static_cast<double>(back.other_gap));
        check(rest.alive && back.alive, "the deck and both characters on every end");
        check(pushed >= 4, "the server shoves the characters");
        check(made <= pushed + 2, "every correction is a shove or one of the deck's two changes of motion");
        for (const Ride* r : {&rest, &back}) {
            check(r->deck_gap < 0.01f && r->other_deck_gap < 0.01f, "each client poses the deck where the server's stood at its carry tick");
            check(r->owner_gap < 0.01f, "the owner's character stands where the server's does on the deck");
            check(r->other_gap < 0.05f, "the other client draws the character on the deck where the server has it");
            check(r->height < 0.05f && r->grounded, "standing on the deck on both ends");
        }
    }
}

// Under a stagger the deck turns by a right angle: the way turns with it, so it ends at the same place of the deck on every end.
JAGE_TEST(carrier, a_stagger_on_a_turning_deck_ends_at_the_same_place_of_it_on_every_side) {
    animation::reset_system();
    animation::link_animation_components();
    core::json::Value v;
    core::json::ParseError error;
    std::vector<std::string> issues;
    animation::MoveModifier m;
    check(core::json::parse(R"({"format":"jage-move-modifier","name":"blast","in":0,"hold":"parts","out":0.1,"parts":[{"kind":"stagger","way":2,"seconds":1.2,"back":0.2}]})", v, error) && animation::modifier_from_json(v, m, issues) && issues.empty(), "the blast is read");
    animation::register_modifier(kBlast, m);
    for (const double loss : {0.0, 0.05}) {
        g_decks.clear();
        g_rider_walks = false, g_shoves = false;
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 2;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) {
            install_deck(s, true, true, true);
            if (s.server()) add(s, "carrier.turn", sim::Group::Simulation, 1, [](ecs::World& w, const sim::Tick&, void* user) {
                const std::uint32_t t = static_cast<Session*>(user)->server()->tick().value;
                const ecs::Entity deck = first<NetCarrier>(w, false);
                if (w.alive(deck)) w.get<scene::Transform>(deck)->rotation = animation::qaxis_angle({0, 1, 0}, 1.5707963f * static_cast<float>(std::clamp(t, kRoundFrom, kRoundTo) - kRoundFrom) / static_cast<float>(kRoundTo - kRoundFrom));
            }, &s);
        };
        LocalHost host(o);
        net::SimProfile way;
        way.latency_ms = 50, way.loss = loss;
        for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
        const auto run_to = [&](std::uint32_t t) { while (host.server().server()->tick().value < t) now += kFrame, host.update(now); };
        run_to(kRoundFrom + 4);
        ecs::World& sw = host.server().world();
        const ecs::Entity rider = owned_by(sw, host.client(0).client()->connection_id());
        const auto on_deck = [](ecs::World& w, ecs::Entity who) {
            const auto& deck = *w.get_read<scene::Transform>(first<NetCarrier>(w, false));
            return animation::qrotate(animation::qconj(deck.rotation), minus(w.get_read<scene::Transform>(who)->position, deck.position));
        };
        const auto began = on_deck(sw, rider);
        const auto deck = sw.get_read<scene::Transform>(first<NetCarrier>(sw, false))->rotation;
        check(animation::react(sw, rider, kBlast, {0, 0, 1}), "the blast is on");
        const auto wanted = animation::qrotate(animation::qconj(deck), {0, 0, 2});
        run_to(380);
        ecs::World &c0 = host.client(0).world(), &c1 = host.client(1).world();
        const auto ended = on_deck(sw, rider), own = on_deck(c0, first<physics::CharacterMotor>(c0, true)), other = on_deck(c1, theirs(c1));
        const auto gone = minus(ended, began);
        std::printf("    loss %.2f: on the deck it went %.3f %.3f of %.3f %.3f m, its owner has it %.4f m and the other client %.4f m beside that\n", loss, static_cast<double>(gone.x), static_cast<double>(gone.z),
                    static_cast<double>(wanted.x), static_cast<double>(wanted.z), static_cast<double>(distance(own, ended)), static_cast<double>(distance(other, ended)));
        check(distance({gone.x, 0, gone.z}, wanted) < 0.06f, "the way turns with the deck");
        check(distance(own, ended) < 0.01f && distance(other, ended) < 0.02f, "every end has it at the same place of the deck");
    }
    g_rider_walks = g_shoves = true;
}

// Two clients' characters on a deck at 5 m/s, 100 ms round trip, hop on it and then leave it for a still pier beside it, walking or in a
// jump: the server and the owner keep the deck's motion in the air, the other client draws no jump at either change of ground.
JAGE_TEST(carrier, a_rider_keeps_the_decks_motion_in_the_air_and_leaves_it_without_a_drawn_jump) {
    for (const bool jumps : {false, true}) {
        g_decks.clear();
        g_pressed.clear();
        g_forward = 0;
        g_presses = 0;
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 2;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.setup = [](Session& s) {
            install_deck(s, false);
            const ecs::Entity pier = s.world().create<scene::Transform, physics::Collider>();
            s.world().get<scene::Transform>(pier)->position = {150, kDeckTop - 0.5f, 18};
            s.world().get<physics::Collider>(pier)->size = {500, 1, 24};
            if (s.client() != nullptr) add(s, "carrier.drive", sim::Group::Input, 0, &drive, g_pressed.emplace_back(std::make_unique<std::uint32_t>(g_presses)).get());
        };
        LocalHost host(o);
        net::SimProfile way;
        way.latency_ms = 50;
        for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
        // one tick of the simulation is two frames
        const auto tick = [&] {
            for (int i = 0; i < 2; ++i) {
                now += kFrame;
                host.update(now);
            }
        };
        for (int i = 0; i < 120; ++i) tick();
        ecs::World& sw = host.server().world();
        ecs::World& c0 = host.client(0).world();
        ecs::World& c1 = host.client(1).world();
        ClientReplication& client = *host.client(0).client();
        const ecs::Entity sc = owned_by(sw, client.connection_id()), mine = first<physics::CharacterMotor>(c0, true);
        const ecs::Entity d1 = first<NetCarrier>(c1, false), other = theirs(c1);
        const bool there = !g_decks.empty() && sw.alive(sc) && c0.alive(mine) && c1.alive(d1) && c1.alive(other);
        check(there, "the deck and both characters on every end");
        if (!there) return;
        const auto at = [](ecs::World& w, ecs::Entity e) { return w.get_read<scene::Transform>(e)->position; };
        const std::uint64_t corrections = client.stats().corrections, shoves = g_decks[0]->shoves;
        const float server_x = at(sw, sc).x - g_decks[0]->before, drawn_x = at(c1, other).x - at(c1, d1).x;
        float server_off = 0, drawn_off = 0, high = 0;
        for (int i = 0; i < 270; ++i) {
            if (i % 45 == 0) ++g_presses;
            tick();
            server_off = std::max(server_off, std::fabs(at(sw, sc).x - g_decks[0]->before - server_x));
            drawn_off = std::max(drawn_off, std::fabs(at(c1, other).x - at(c1, d1).x - drawn_x));
            high = std::max(high, at(c1, other).y - kDeckTop);
        }
        const std::uint64_t hop_corrections = client.stats().corrections - corrections, hop_shoves = g_decks[0]->shoves - shoves;
        // over to the pier, then it stands there
        g_forward = 1;
        float step = 0, last = at(c1, other).x;
        bool pressed = false;
        for (int i = 0; i < 240; ++i) {
            if (jumps && !pressed && at(sw, sc).z > 5) {
                ++g_presses;
                pressed = true;
            }
            if (at(sw, sc).z > 9) g_forward = 0;
            tick();
            const float x = at(c1, other).x;
            step = std::max(step, std::fabs(x - last));
            last = x;
        }
        const physics::CharacterMotor& m = *sw.get_read<physics::CharacterMotor>(sc);
        scene::Transform simulated = *c0.get_read<scene::Transform>(mine);
        (void)client.simulated_pose(mine, simulated);
        const float owner_gap = distance(simulated.position, at(sw, sc)), other_gap = distance(at(c1, other), at(sw, sc));
        const std::uint64_t made = client.stats().corrections - corrections, pushed = g_decks[0]->shoves - shoves;
        std::printf("    %s: hopping at most %.4f m (server) and %.4f m (other client) off its place on the deck, %.2f m high, %llu corrections with %llu shoves; "
                    "to the pier at most %.4f m a tick drawn, %llu corrections with %llu shoves, at the end %.4f m (owner) and %.4f m (other client) off\n",
                    jumps ? "jumps off" : "walks off", static_cast<double>(server_off), static_cast<double>(drawn_off), static_cast<double>(high),
                    static_cast<unsigned long long>(hop_corrections), static_cast<unsigned long long>(hop_shoves), static_cast<double>(step),
                    static_cast<unsigned long long>(made), static_cast<unsigned long long>(pushed), static_cast<double>(owner_gap), static_cast<double>(other_gap));
        check(high > 0.8f, "the other client sees the hops");
        check(server_off < 0.01f, "in the air the server's character stays over its place on the deck");
        check(drawn_off < 0.05f, "the other client draws it over its place on the deck");
        check(hop_corrections <= hop_shoves && made <= pushed, "the owner predicts the hops and the way off");
        // the deck goes 0.167 m a tick and a fading offset at most 0.1 m
        check(step < 0.3f, "the other client draws no jump when it leaves the deck");
        check(at(sw, sc).z > 8 && m.grounded && m.carrier.id == 0 && std::fabs(m.velocity.x) < 1e-3f, "standing on the pier");
        check(owner_gap < 0.01f && other_gap < 0.05f, "every end has it at one place");
    }
    g_forward = 0;
}

// A hundred crates that move every tick want more than a snapshot of 300 bytes holds: the deck goes into every one all the same, so it
// moves evenly on the client and its rider corrects on shoves alone, and the crates share the rest.
JAGE_TEST(carrier, a_full_snapshot_leaves_out_no_carrier) {
    struct Crowd {
        Session* session = nullptr;
        std::vector<ecs::Entity> crates;
    };
    static std::vector<std::unique_ptr<Crowd>> crowds;
    crowds.clear();
    g_decks.clear();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.snapshot_bytes = 300;
    o.setup = [](Session& s) {
        install_deck(s, false);
        const ecs::Entity crate = s.world().create<scene::Transform>();
        const GhostConfig config{.name = "carrier.crate", .mode = NetGhostMode::Interpolated};
        if (ServerReplication* sr = s.server()) {
            (void)sr->register_prefab(crate, config);
            auto c = std::make_unique<Crowd>();
            c->session = &s;
            add(s, "carrier.crowd", sim::Group::Simulation, 3, [](ecs::World& w, const sim::Tick&, void* user) {
                auto& crowd = *static_cast<Crowd*>(user);
                ServerReplication& server = *crowd.session->server();
                while (crowd.crates.size() < 100) crowd.crates.push_back(server.spawn(ghost_type("carrier.crate"), 0));
                const float t = static_cast<float>(server.tick().value) / 30.0f;
                for (std::size_t i = 0; i < crowd.crates.size(); ++i) {
                    const float phase = t + static_cast<float>(i) * 0.37f;
                    w.get<scene::Transform>(crowd.crates[i])->position = {std::sin(phase) * 7 + 40, 3 + std::sin(phase * 1.7f), std::cos(phase * 1.3f) * 9 - 40};
                }
            }, c.get());
            crowds.push_back(std::move(c));
        } else if (ClientReplication* cr = s.client()) (void)cr->register_prefab(crate, config);
    };
    LocalHost host(o);
    net::SimProfile way;
    way.latency_ms = 50;
    (void)host.set_profile(0, way, way);
    const auto tick = [&] {
        for (int i = 0; i < 2; ++i) {
            now += kFrame;
            host.update(now);
        }
    };
    for (int i = 0; i < 240; ++i) tick();
    ecs::World& cw = host.client(0).world();
    ClientReplication& client = *host.client(0).client();
    const ecs::Entity deck = first<NetCarrier>(cw, false), rider = first<physics::CharacterMotor>(cw, true);
    check(cw.alive(deck) && cw.alive(rider) && !g_decks.empty(), "the deck and the character on the client");
    if (!cw.alive(deck) || !cw.alive(rider) || g_decks.empty()) return;
    std::vector<ecs::Entity> crates;
    ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<NetCarrier>(), ecs::type_id<physics::CharacterMotor>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { for (std::uint32_t i = 0; i < v.count; ++i) if (v.enabled(i)) crates.push_back(v.entities()[i]); });
    std::vector<schema::Vec3> before;
    for (const ecs::Entity e : crates) before.push_back(cw.get_read<scene::Transform>(e)->position);
    const std::uint64_t corrections = client.stats().corrections, shoves = g_decks[0]->shoves;
    const float even = kDeckSpeed / 30.0f;
    float uneven = 0, last = cw.get_read<scene::Transform>(deck)->position.x;
    for (int i = 0; i < 300; ++i) {
        tick();
        const float x = cw.get_read<scene::Transform>(deck)->position.x;
        uneven = std::max(uneven, std::fabs(x - last - even));
        last = x;
    }
    std::size_t moved = 0;
    for (std::size_t i = 0; i < crates.size(); ++i) moved += distance(cw.get_read<scene::Transform>(crates[i])->position, before[i]) > 0.01f;
    const std::uint64_t made = client.stats().corrections - corrections, pushed = g_decks[0]->shoves - shoves;
    std::printf("    the deck's step at most %.4f m off %.4f m a tick, %llu corrections with %llu shoves, %zu of %zu crates moved\n", static_cast<double>(uneven), static_cast<double>(even),
                static_cast<unsigned long long>(made), static_cast<unsigned long long>(pushed), moved, crates.size());
    check(uneven < 0.01f, "the deck moves evenly on the client");
    check(pushed >= 3 && made <= pushed, "every correction is a shove");
    check(crates.size() == 100 && moved == 100, "the crates share the rest of each snapshot");
}

// Carriers far from every focus take their share of a snapshot by priority; one under a character in sight goes first at any distance.
JAGE_TEST(carrier, far_carriers_leave_a_full_snapshot_to_what_is_near) {
    struct Fleet {
        Session* session = nullptr;
        std::vector<ecs::Entity> ships, crates;
    };
    static std::vector<std::unique_ptr<Fleet>> fleets;
    for (const float radius : {0.0f, 2000.0f}) {
        fleets.clear();
        g_decks.clear();
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.snapshot_bytes = 300;
        o.server.carrier_radius = radius;
        o.setup = [](Session& s) {
            install_deck(s, false);
            const ecs::Entity ship = s.world().create<scene::Transform, physics::RigidBody, physics::Collider, NetCarrier>();
            s.world().get<physics::RigidBody>(ship)->motion = physics::MotionType::Kinematic;
            const ecs::Entity crate = s.world().create<scene::Transform>();
            const GhostConfig ship_config{.name = "carrier.ship", .mode = NetGhostMode::Interpolated}, crate_config{.name = "carrier.crate", .mode = NetGhostMode::Interpolated};
            if (ServerReplication* sr = s.server()) {
                (void)sr->register_prefab(ship, ship_config);
                (void)sr->register_prefab(crate, crate_config);
                auto f = std::make_unique<Fleet>();
                f->session = &s;
                add(s, "carrier.fleet", sim::Group::Simulation, 3, [](ecs::World& w, const sim::Tick&, void* user) {
                    auto& fleet = *static_cast<Fleet*>(user);
                    ServerReplication& server = *fleet.session->server();
                    if (server.tick().value < 90) return;  // the character is on its deck
                    while (fleet.ships.size() < 60) fleet.ships.push_back(server.spawn(ghost_type("carrier.ship"), 0));
                    while (fleet.crates.size() < 100) fleet.crates.push_back(server.spawn(ghost_type("carrier.crate"), 0));
                    const float t = static_cast<float>(server.tick().value) / 30.0f;
                    const auto sway = [&](const std::vector<ecs::Entity>& all, schema::Vec3 at) {
                        for (std::size_t i = 0; i < all.size(); ++i) {
                            const float phase = t + static_cast<float>(i) * 0.37f;
                            w.get<scene::Transform>(all[i])->position = {at.x + std::sin(phase) * 7, at.y + std::sin(phase * 1.7f), at.z + std::cos(phase * 1.3f) * 9};
                        }
                    };
                    sway(fleet.ships, {0, 3, 1000});
                    sway(fleet.crates, {60, 3, -40});
                }, f.get());
                fleets.push_back(std::move(f));
            } else if (ClientReplication* cr = s.client()) {
                (void)cr->register_prefab(ship, ship_config);
                (void)cr->register_prefab(crate, crate_config);
            }
        };
        LocalHost host(o);
        net::SimProfile way;
        way.latency_ms = 50;
        (void)host.set_profile(0, way, way);
        const auto tick = [&] {
            for (int i = 0; i < 2; ++i) {
                now += kFrame;
                host.update(now);
            }
        };
        for (int i = 0; i < 360; ++i) tick();
        ecs::World& cw = host.client(0).world();
        ecs::Entity deck{};
        ecs::Query q(cw, ecs::QueryDesc{{ecs::type_id<NetGhost>(), ecs::type_id<NetCarrier>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) {
            for (std::uint32_t i = 0; i < v.count; ++i)
                if (v.get_read<NetGhost>()[i].type == ghost_type("carrier.deck")) deck = v.entities()[i];
        });
        check(cw.alive(deck), "the deck on the client");
        if (!cw.alive(deck)) return;
        const auto sent = [&](std::string_view name) {
            for (const GhostTypeStats& t : host.server().server()->type_stats())
                if (t.name == name) return t.bytes;
            return std::uint64_t{0};
        };
        const std::uint64_t ships = sent("carrier.ship"), crates = sent("carrier.crate");
        const float even = kDeckSpeed / 30.0f;
        float uneven = 0, last = cw.get_read<scene::Transform>(deck)->position.x;
        for (int i = 0; i < 300; ++i) {
            tick();
            const float x = cw.get_read<scene::Transform>(deck)->position.x;
            uneven = std::max(uneven, std::fabs(x - last - even));
            last = x;
        }
        const auto far_bytes = static_cast<double>(sent("carrier.ship") - ships), near_bytes = static_cast<double>(sent("carrier.crate") - crates);
        const double share = far_bytes / std::max(1.0, far_bytes + near_bytes);
        std::printf("    first within %.0f m: ships 1000 m away take %.0f B, crates beside the way %.0f B (%.0f percent), the deck's step at most %.4f m off\n", static_cast<double>(radius), far_bytes, near_bytes,
                    share * 100, static_cast<double>(uneven));
        check(radius > 0 ? share > 0.3 : share > 0 && share < 0.25, "far carriers take their share by priority");
        check(uneven < 0.01f, "the deck under the character goes first at any radius");
    }
}

JAGE_TEST(carrier, third_person_predicts_stance_and_interpolates_the_other_rider) {
    if (!schema::find_type("ThirdPerson")) { check(false, "third-person ghost schema registered"); return; }
    g_decks.clear();
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_deck(s, false, true); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    g_rider_walks = true;
    for (int i = 0; i < 390; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& peer = host.client(1).world();
    auto& server = host.server().world();
    const auto mine = first<character::ThirdPerson>(owner, true);
    const auto remote = theirs(peer);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the ghost"); return; }
    check(owner.has<NetPredicted>(mine) && !peer.has<NetPredicted>(remote), "only the owner predicts");
    const auto* state = server.get_read<character::ThirdPerson>(body);
    check(state && state->armed && state->crouched && state->velocity.z > 0.3f && state->velocity.z < 0.4f, "server applies intent at its own speed");
    check(owner.get_read<character::ThirdPerson>(mine)->crouched && peer.get_read<character::ThirdPerson>(remote)->armed, "stance reaches both clients");
    // standing crouched on the deck, sampled as the deck tests sample, between two shoves
    g_rider_walks = false;
    while (now < static_cast<std::int64_t>(12.2 * 1e9)) { now += kFrame; host.update(now); }
    const auto ride = look(host, false);
    std::printf("    crouched rider on the deck: %.4f m (owner) %.4f m (other client) off the server's place\n", static_cast<double>(ride.owner_gap),
                static_cast<double>(ride.other_gap));
    check(ride.owner_gap < 0.01f && ride.other_gap < 0.05f, "predicted and interpolated positions stay on the moving support");
    check(host.client(0).client()->stats().resimulated_ticks > 0, "server shove triggers replay");
    g_rider_walks = true;
}

// Ten snapshots a second at 30 Hz and a quarter of them lost to the observer: the single Land tick is mostly never drawn,
// the landing count still reaches the observer whole.
JAGE_TEST(carrier, an_observer_counts_every_landing_between_dropped_snapshots) {
    if (!schema::find_type("ThirdPerson")) { check(false, "third-person ghost schema registered"); return; }
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.server.send_hz = 10;
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_course(s, false, false); };
    LocalHost host(options);
    net::SimProfile up, down;
    up.latency_ms = down.latency_ms = 30;
    (void)host.set_profile(0, up, down);
    down.loss = 0.25;
    (void)host.set_profile(1, up, down);
    const auto frames = [&](int count, auto&& each) { for (int i = 0; i < count; ++i) { now += kFrame; host.update(now); each(); } };
    frames(120, [] {});
    auto& server = host.server().world();
    auto& peer = host.client(1).world();
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    const auto remote = theirs(peer);
    if (!server.alive(body) || !peer.alive(remote)) { check(false, "the walker and its ghost on the observer"); return; }
    const auto* drawn = peer.get_read<character::ThirdPerson>(remote);
    const std::uint8_t first = server.get_read<character::ThirdPerson>(body)->landings;
    std::uint8_t last = drawn->landings;
    std::uint32_t counted = 0, lands = 0;
    bool landing = false;
    const auto observe = [&] {
        const auto* now_drawn = peer.get_read<character::ThirdPerson>(remote);
        counted += static_cast<std::uint8_t>(now_drawn->landings - last);
        last = now_drawn->landings;
        if (now_drawn->air == character::AirPhase::Land && !landing) ++lands;
        landing = now_drawn->air == character::AirPhase::Land;
    };
    for (int jump = 0; jump < 6; ++jump) {
        ++g_presses;
        frames(90, observe);
    }
    frames(60, observe);
    const auto made = static_cast<std::uint8_t>(server.get_read<character::ThirdPerson>(body)->landings - first);
    std::printf("    %u landings on the server, %u counted by the observer, %u Land ticks drawn\n", static_cast<unsigned>(made), counted, lands);
    check(made == 6, "each jump lands once on the server");
    check(counted == made, "the observer counts every landing");
    check(lands < made, "the single Land tick alone misses landings");
}

// A crossing predicted by its owner, corrected by the server in its middle and replayed from the restored start, destination,
// crest and phase, ends where the server's does; the other client draws the same crossing.
JAGE_TEST(carrier, a_predicted_crossing_replays_from_its_restored_state_and_reaches_the_observer) {
    if (!schema::find_type("ThirdPerson")) { check(false, "third-person ghost schema registered"); return; }
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_course(s, true, true); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    for (int i = 0; i < 120; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& peer = host.client(1).world();
    auto& server = host.server().world();
    const auto mine = first<character::ThirdPerson>(owner, true);
    const auto remote = theirs(peer);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the walker"); return; }
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t before = client.stats().corrections;
    g_forward = 1;
    ++g_presses;
    bool crossing = false, matched = true, observed = false;
    std::uint64_t during = 0;
    for (int i = 0; i < 180; ++i) {
        now += kFrame;
        host.update(now);
        const auto& predicted = *owner.get_read<character::ThirdPerson>(mine);
        const auto& authority = *server.get_read<character::ThirdPerson>(body);
        if (predicted.traversal != character::TraversalKind::None) {
            g_forward = 0;
            crossing = true;
            if (authority.traversal != character::TraversalKind::None)
                matched = matched && distance(predicted.start, authority.start) < 1e-4 && distance(predicted.destination, authority.destination) < 1e-4 &&
                          std::abs(predicted.crest - authority.crest) < 1e-4f;
        }
        if (crossing && predicted.traversal != character::TraversalKind::None) during = client.stats().corrections - before;
        observed |= peer.get_read<character::ThirdPerson>(remote)->traversal == character::TraversalKind::Mantle;
    }
    scene::Transform simulated = *owner.get_read<scene::Transform>(mine);
    (void)client.simulated_pose(mine, simulated);
    const auto at = server.get_read<scene::Transform>(body)->position;
    const auto drawn = peer.get_read<scene::Transform>(remote)->position;
    std::printf("    %llu corrections inside the crossing, %u bonus writes; owner %.4f m and observer %.4f m off the server, on the shelf at %.4f m\n",
                static_cast<unsigned long long>(during), g_courses.empty() ? 0u : g_courses[0]->bonuses, static_cast<double>(distance(simulated.position, at)),
                static_cast<double>(distance(drawn, at)), static_cast<double>(at.y));
    check(crossing && server.get_read<character::ThirdPerson>(body)->traversal == character::TraversalKind::None, "the owner predicted the crossing and it ended");
    check(!g_courses.empty() && g_courses[0]->bonuses >= 1 && during == 1, "one server change inside the crossing costs one correction: the replay matches");
    check(matched, "start, destination and crest match the server's while both cross");
    check(std::abs(at.y - 1.31f) < 0.05f && distance(simulated.position, at) < 0.01f, "the replayed crossing ends on the shelf where the server's does");
    check(observed && distance(drawn, at) < 0.05f, "the other client draws the crossing and its end");
}

// The way ahead of a walker that starts, is corrected in its run, stops, turns back and jumps: the owner's matcher holds the server's
// path and take of every tick, and the other client reads the start from the state it receives. `view`: degrees the view turns in a tick of the run.
void compare_takes(bool turns, float view) {
    matching_rig::register_assets();
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::array<Matches, 3> notes;
    for (Matches& n : notes) n.turns = turns;
    std::size_t installed = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [&](Session& s) { install_course(s, false, true, false, false, &notes.at(installed++)); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    float promised = 0;
    const auto go = [&](float forward, int frames) {
        g_forward = forward;
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            host.update(now);
            const auto remote = theirs(host.client(1).world());
            const auto* seen = host.client(1).world().get_read<animation::MotionMatcher>(remote);
            const auto* body = host.client(1).world().get_read<character::ThirdPerson>(remote);
            if (forward > 0 && seen && body && seen->trajectory.size() == 3) promised = std::max(promised, seen->trajectory[2].position.y - body->velocity.z);
        }
    };
    go(0, 120);
    const auto of = [&](const Session& session) -> Matches& { return *std::ranges::find(notes, &session, &Matches::session); };
    Matches &served = of(host.server()), &owned = of(host.client(0));
    served.owner = host.client(0).client()->connection_id();
    const std::uint64_t before = host.client(0).client()->stats().corrections;
    const std::uint32_t begin = host.server().server()->tick().value;
    g_view = view;
    go(1, view == 0 ? 60 : 90);
    g_view = 0;
    go(0, 40);
    go(-1, 40);
    ++g_presses;
    go(-1, 90);
    const std::uint32_t end = host.server().server()->tick().value;
    std::uint32_t compared = 0, differ = 0, seen = 0, circling = 0;
    float most = 0;
    for (std::uint32_t t = begin; t < end; ++t) {
        const auto a = served.ticks.find(t), b = owned.ticks.find(t);
        if (a == served.ticks.end() || b == owned.ticks.end()) continue;
        ++compared;
        const Match &x = a->second, &y = b->second;
        bool same = x.take == y.take && x.time == y.time && x.tags == y.tags && x.yaw == y.yaw && x.body_turn == y.body_turn && x.move == y.move && x.wish_turn == y.wish_turn;
        circling += x.wish_turn != 0 ? 1 : 0;
        most = std::max(most, std::abs(x.body_turn));
        for (std::size_t i = 0; i < 3; ++i)
            same = same && x.path[i].position.x == y.path[i].position.x && x.path[i].position.y == y.path[i].position.y && x.path[i].facing_deg == y.path[i].facing_deg;
        differ += same ? 0 : 1;
        if (x.take >= 0) seen |= 1u << x.take;
    }
    const std::uint64_t corrections = host.client(0).client()->stats().corrections - before;
    std::printf("    %u ticks, %u differ, takes 0x%x, %llu corrections; the other client saw a start of %.2f m ahead of its speed; the body stood %.1f degrees off the capsule; %u ticks of a circle\n", compared, differ, seen,
                static_cast<unsigned long long>(corrections), static_cast<double>(promised), static_cast<double>(most), circling);
    check(view == 0 ? circling == 0 : circling > 20, "the wish turns on under the turning view alone");
    check(compared + 2 >= end - begin && compared > 100 && differ == 0, "the owner's path, tags, take and facing are the server's on every tick");
    check(turns ? most > 30 : most == 0, "the body turns as its take where that is on");
    check(corrections >= 1 && !g_courses.empty() && g_courses[0]->bonuses >= 1, "the server's change in the run costs a correction");
    const std::uint32_t takes = 1u << matching_rig::Start | 1u << matching_rig::Stop | 1u << matching_rig::Reversal | 1u << matching_rig::Jump;
    check((seen & takes) == takes, "the script plays a start, a stop, a turn back and a jump");
    check(promised > 1, "the other client's path leads on from a start");
}
JAGE_TEST(carrier, the_owner_and_the_server_choose_the_same_takes_through_a_correction) {
    for (const bool turns : {false, true}) compare_takes(turns, 0);
    compare_takes(false, 2);
}

// Who watches sees the landing the owner has: a jump of 4 m in a run ends in the hard take, one of 0.8 m in the light one.
JAGE_TEST(carrier, a_watching_client_sees_the_landing_the_owner_has) {
    enum { Idle, Run, Flight, Light, Hard };
    const animation::Skeleton rig = matching_rig::biped();
    const auto still = [](float) { return std::array<float, 2>{0, 0}; };
    const auto ahead = [](float) { return std::array<float, 2>{0, 4}; };
    const auto slower = [](float) { return std::array<float, 2>{0, 3.2f}; };
    const auto level = [](float) { return 0.0f; };
    const std::vector<animation::Clip> clips{matching_rig::take(&rig, "idle", 1, true, still, level), matching_rig::take(&rig, "run", 1, true, ahead, level, 0.7f), matching_rig::take(&rig, "flight", 1, true, ahead, level),
                                             matching_rig::take(&rig, "light", 0.6f, false, ahead, level), matching_rig::take(&rig, "hard", 0.6f, false, slower, level)};
    animation::PoseDbDocument doc;
    doc.horizons = matching_rig::kHorizons;
    constexpr std::uint32_t kLight = 64, kHard = 128;
    doc.clips = {{"0000000000000001", matching_rig::kGround, true}, {"0000000000000001", matching_rig::kGround, true}, {"0000000000000001", matching_rig::kAir, true}, {"0000000000000001", matching_rig::kGround | kLight, false}, {"0000000000000001", matching_rig::kGround | kHard, false}};
    std::vector<const animation::Clip*> all;
    for (const animation::Clip& c : clips) all.push_back(&c);
    animation::PoseDatabase db;
    std::vector<std::string> warnings;
    std::string error;
    check(animation::build_pose_database(doc, rig, nullptr, all, db, warnings, error), "the database is built");
    animation::reset_system();
    animation::link_animation_components();
    animation::register_pose_database(matching_rig::kDatabase, db);
    struct Way { const char* name; std::uint32_t send_hz; NetGhostMode mode; };
    for (const Way& shown : {Way{"drawn between ten snapshots a second", 10, NetGhostMode::OwnerPredicted}, Way{"predicted by every client", 0, NetGhostMode::Predicted}})
        for (const float height : {0.8f, 4.0f}) {
        g_courses.clear(), g_pressed.clear();
        g_forward = 0, g_view = 0, g_presses = 0;
        std::int64_t now = 0;
        std::array<Matches, 3> notes;
        for (Matches& n : notes) n.turns = true;
        std::size_t installed = 0;
        LocalHostOptions options;
        options.clients = 2;
        options.profile = "none";
        options.clock = [&now] { return now; };
        options.setup = [&](Session& s) { install_course(s, false, false, false, false, &notes.at(installed++), height, shown.mode); };
        options.server.send_hz = shown.send_hz;
        LocalHost host(options);
        net::SimProfile way;
        way.latency_ms = 50;
        for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
        std::array<std::uint32_t, 3> lands{};  // the takes each side draws while the body lands
        for (int i = 0; i < 300; ++i) {
            g_forward = i < 90 ? 0.0f : 1.0f;
            if (i == 120) ++g_presses;
            now += kFrame;
            host.update(now);
            auto &server = host.server().world(), &owner = host.client(0).world(), &watcher = host.client(1).world();
            const std::pair<ecs::World*, ecs::Entity> bodies[] = {{&server, owned_by(server, host.client(0).client()->connection_id())}, {&owner, first<character::ThirdPerson>(owner, true)}, {&watcher, theirs(watcher)}};
            for (std::size_t k = 0; k < 3; ++k) {
                const auto* m = bodies[k].first->get_read<animation::MotionMatchState>(bodies[k].second);
                if (m && (m->clip_index == Light || m->clip_index == Hard)) lands[k] |= 1u << m->clip_index;
            }
        }
        std::printf("    %s, a jump of %.1f m: lands in %x on the server, %x with the owner, %x with the one who watches\n", shown.name, static_cast<double>(height), lands[0], lands[1], lands[2]);
        const std::uint32_t wanted = 1u << (height > 1 ? Hard : Light);
        check(lands[0] == wanted && lands[1] == wanted && lands[2] == wanted, "every side plays the landing of the owner, and no other");
    }
    matching_rig::register_assets();
}

// What a walker's modifiers are after a tick on one side of the line, by the connection it belongs to.
struct Moves {
    Session* session = nullptr;
    std::map<std::int32_t, std::map<std::uint32_t, std::string>> ticks, takes, tells;  // the components as text
    std::map<std::int32_t, std::map<std::string, std::uint32_t>> signals;  // as a machine shows them
    std::uint64_t read = 0;
};
constexpr std::uint64_t kLimp = 0xA1, kTired = 0xA2, kBound = 0xA4, kWound = 0xA5;
int g_asked = 0;  // of the server for its first walker: 1 the limp, 2 half of it, 3 none, 4 one its wound holds and a lowest speed, 5 a deeper wound, 6 none again, 7 one nobody foresees, 8 none again, 9 a blast
void ask(ecs::World& w, const sim::Tick&, void* user) {
    const ecs::Entity e = owned_by(w, *static_cast<const std::int32_t*>(user));
    if (g_asked == 0 || !w.alive(e)) return;
    if (g_asked == 1) (void)animation::put_modifier(w, e, kLimp);
    if (g_asked == 2) (void)animation::set_modifier_strength(w, e, kLimp, 0.5f);
    if (g_asked == 3) (void)animation::take_modifier(w, e, kLimp);
    if (g_asked == 4) w.get<WalkerWound>(e)->depth = 0.4f, (void)animation::put_modifier(w, e, kBound), w.get<animation::MoveModifiers>(e)->lowest_speed = 1.5f;
    if (g_asked == 5) w.get<WalkerWound>(e)->depth = 0.9f;
    if (g_asked == 6) (void)animation::take_modifier(w, e, kBound);
    if (g_asked == 7) (void)animation::put_modifier(w, e, kWound);
    if (g_asked == 8) (void)animation::take_modifier(w, e, kWound);
    if (g_asked == 9) (void)animation::react(w, e, kBlast, {1, 0, 0}, {.strength = 0.9f, .seed = 7});
    g_asked = 0;
}
void note_moves(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Moves*>(user);
    const NetTick at = s.session->server() ? s.session->server()->tick() : predicted_tick(w);
    for (const animation::SignalShown& shown : animation::signals_shown(w, s.read)) {
        s.read = shown.number;
        if (const auto* owner = w.get_read<NetOwner>(shown.figure)) ++s.signals[owner->connection][std::string(schema::intern_text(shown.name))];
    }
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MoveModifiers>(), ecs::type_id<NetOwner>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
        const auto& moves = *w.get_read<animation::MoveModifiers>(e);
        animation::MotionMatchState matched = *w.get_read<animation::MotionMatchState>(e);
        const std::int32_t walker = w.get_read<NetOwner>(e)->connection;
        matched.last_cost = 0;  // shown only, no part of the predicted state
        s.ticks[walker][at.value] = core::json::write_line(schema::to_json(*schema::find_type("MoveModifiers"), &moves));
        core::json::Array tells;
        // a walker that came in this step has not told anything yet
        if (const auto* events = w.get_read<animation::AnimationEvents>(e)) for (const animation::AnimationEventRecord& r : events->events) tells.push_back(schema::to_json(*schema::find_type("AnimationEventRecord"), &r));
        s.tells[walker][at.value] = core::json::write_line(core::json::Value(std::move(tells)));
        s.takes[walker][at.value] = core::json::write_line(schema::to_json(*schema::find_type("MotionMatchState"), &matched));
    }
}
// `others`: how a client moves the walkers that are not its own; `send_hz`: how often the server sends, 0 every tick.
void modifiers_course(NetGhostMode others, std::uint32_t send_hz = 0) {
    matching_rig::register_assets();
    const auto document = [](std::uint64_t id, const char* text) {
        core::json::Value v;
        core::json::ParseError error;
        std::vector<std::string> issues;
        animation::MoveModifier m;
        check(core::json::parse(text, v, error) && animation::modifier_from_json(v, m, issues) && issues.empty(), "the modifier is read");
        animation::register_modifier(id, m);
    };
    const animation::Skeleton rig = matching_rig::biped();
    animation::register_clip(0xA3, matching_rig::take(&rig, "limp", 0.8f, true, [](float) { return std::array<float, 2>{0, 1}; }, [](float) { return 0.0f; }, 0.3f));
    document(kLimp, R"({"format":"jage-move-modifier","name":"limp","in":0.5,"out":0.7,"parts":[{"kind":"pace","run":[1,0.5]},{"kind":"signal","event":"limps"},{"kind":"signal","event":"walks","at":"end"},{"kind":"gait","leg":"left","ground_time":[1,0.6]},{"kind":"layer","clip":"00000000000000a3"}]})");
    document(kTired, R"({"format":"jage-move-modifier","name":"tired","in":0.3,"out":0.3,"hold":1,"parts":[{"kind":"pace","run":[1,0.9]},{"kind":"signal","event":"tired"},{"kind":"signal","event":"rested","at":"end"}]})");
    document(kBlast, R"({"format":"jage-move-modifier","name":"blast","group":"reaction","rank":50,"in":0,"hold":"parts","out":0.2,"parts":[{"kind":"flinch","seconds":0.35,"trunk":[0,24]},{"kind":"stagger","way":[0.4,2.2],"seconds":[0.8,1.6],"back":[0.2,0.5],"dodge_from":0.4,"lean":[5,18]}]})");
    document(kWound, R"({"format":"jage-move-modifier","name":"wound","in":0.2,"out":0.2,"parts":[{"kind":"signal","event":"hit"},{"kind":"signal","event":"healed","at":"end"}]})");
    document(kBound, R"({"format":"jage-move-modifier","name":"bound","in":0.3,"out":0.3,"strength_from":{"component":"WalkerWound","field":"depth","from":0,"to":1},"parts":[{"kind":"pace","run":[1,0.6]}]})");
    g_courses.clear(), g_pressed.clear();
    g_forward = 0, g_view = 0, g_presses = 0, g_asked = 0;
    std::array<Matches, 4> matches;
    std::array<Moves, 4> notes;
    for (Matches& m : matches) m.modifiers = true;
    std::size_t installed = 0;
    std::int64_t now = 0;
    std::int32_t first_walker = 0;
    LocalHostOptions options;
    options.clients = 3;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [&](Session& s) {
        const std::size_t i = installed++;
        install_course(s, false, false, false, false, &matches.at(i), 0, others);
        notes.at(i).session = &s;
        add(s, "course.moves", sim::Group::Predicted, INT_MAX, &note_moves, &notes.at(i));
        if (s.server()) add(s, "course.ask", sim::Group::Simulation, 3, &ask, &first_walker);
        // a press puts the other one on, in the same tick with its player and on the server
        add(s, "course.tire", sim::Group::Predicted, -1050, [](ecs::World& w, const sim::Tick&, void*) {
            ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MoveModifiers>(), ecs::type_id<CharacterCommand>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            std::vector<ecs::Entity> tired;
            for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) if (w.get_read<CharacterCommand>(e)->jump.count > 0) tired.push_back(e);
            for (const auto e : tired) (void)animation::put_modifier(w, e, kTired);
        }, nullptr);
        // the last one joins later
        if (i == 3) (void)s.world().remove(s.client()->connection(), ecs::type_id<NetInGame>());
    };
    options.server.send_hz = send_hz;
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 60, way.jitter_ms = 10, way.loss = 0.05;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    const auto go = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            host.update(now);
        }
    };
    const auto tick = [&] { return host.server().server()->tick().value; };
    g_forward = 1;
    go(150);
    first_walker = host.client(0).client()->connection_id();
    // the ticks a client cannot know of yet what the server alone did
    constexpr std::uint32_t kArrives = 40;
    std::vector<std::uint32_t> acts;
    const auto act = [&](int what, int frames) { g_asked = what; acts.push_back(tick()); go(frames); };
    const std::uint32_t begin = tick();
    act(1, 20);
    host.client(2).world().add(host.client(2).client()->connection(), ecs::type_id<NetInGame>());
    const std::uint32_t joined = tick();
    go(320);
    act(2, 240);
    ++g_presses;
    acts.push_back(tick());
    go(240);
    act(3, 240);
    // the server alone puts on one whose strength a field holds, changes the field and takes it off
    act(4, 160);
    act(5, 160);
    act(6, 160);
    // the client's own comes before the news of an earlier one: the server counts them the other way round
    act(7, 2);
    ++g_presses;
    acts.push_back(tick());
    go(240);
    act(8, 160);
    // a blast on the server: the news comes while the figure staggers, and it goes on from the tick it is at
    const std::uint32_t blast = tick();
    act(9, 200);
    const std::uint32_t end = tick();
    const Moves& server = *std::ranges::find(notes, &host.server(), &Moves::session);
    std::uint32_t distinct = 0;
    for (std::uint32_t t = begin + 1; t < end; ++t) if (server.ticks.contains(first_walker)) distinct += server.ticks.at(first_walker).contains(t) && server.ticks.at(first_walker).contains(t - 1) && server.ticks.at(first_walker).at(t) != server.ticks.at(first_walker).at(t - 1) ? 1 : 0;
    for (std::size_t c = 0; c < 3; ++c) {
        const Moves& client = *std::ranges::find(notes, &host.client(c), &Moves::session);
        std::uint32_t compared = 0, differ = 0, tell_else = 0, early = 0, longest = 0;
        std::array<std::uint32_t, 2> takes{}, other_takes{};  // of the own walker, of one it watches
        const std::int32_t own = host.client(c).client()->connection_id();
        for (const auto& [walker, ticks] : client.ticks) {
            if (!server.ticks.contains(walker) || (others != NetGhostMode::Predicted && walker != own)) continue;
            for (const auto& [t, h] : ticks) {
                const auto a = server.ticks.at(walker).find(t);
                if (t < begin || t >= end || a == server.ticks.at(walker).end()) continue;
                const bool open = std::ranges::any_of(acts, [&](std::uint32_t at) { return t >= at && t < at + kArrives; }) || (t >= joined && t < joined + 2 * kArrives);
                (open ? early : compared) += 1;
                if (open && a->second != h) for (const std::uint32_t at : acts) if (t >= at && t < at + kArrives) longest = std::max(longest, t - at + 1);
                if (!open) {
                    tell_else += server.tells.at(walker).at(t) != client.tells.at(walker).at(t) ? 1 : 0;
                    const std::size_t of = walker == own ? 0 : 1;
                    ++takes[of];
                    other_takes[of] += server.takes.at(walker).at(t) != client.takes.at(walker).at(t) ? 1 : 0;
                }
                if (open || a->second == h || differ++ != 0) continue;
                const std::size_t at = static_cast<std::size_t>(std::ranges::mismatch(a->second, h).in1 - a->second.begin()), from = at < 80 ? 0 : at - 80;
                std::printf("    walker %d at tick %u\n      the server %s\n      a client   %s\n", walker, t, a->second.substr(from, 240).c_str(), h.substr(from, 240).c_str());
            }
        }
        std::printf("    client %zu: %u ticks of %zu walkers, %u differ, %u while the news was on its way, which took %u ticks at most; another take in %u of %u ticks of its own walker and %u of %u of those it watches\n", c, compared, client.ticks.size(), differ, early, longest, other_takes[0], takes[0], other_takes[1], takes[1]);
        for (const auto& [walker, signals] : server.signals) for (const auto& [name, count] : signals) {
            const auto& mine = client.signals.contains(walker) ? client.signals.at(walker) : std::map<std::string, std::uint32_t>{};
            const std::uint32_t here = mine.contains(name) ? mine.at(name) : 0;
            // the last client joined after the limp had begun
            const std::uint32_t wanted = c == 2 && name == "limps" ? 0 : count;
            if (here != wanted) std::printf("      walker %d%s: %u times %s, %u on the server\n", walker, walker == own ? ", its own" : "", here, name.c_str(), count);
            check(count == (name == "tired" || name == "rested" ? 2u : 1u) && here == wanted, "a signal comes once wherever its figure is seen");
        }
        check(tell_else == 0, "what a figure tells in a tick is the same on every side");
        check(server.signals.contains(first_walker) && server.signals.at(first_walker).size() == 6, "every one began and ended");
        check(compared > 200 && differ == 0, "a client holds the server's modifiers and clocks at every tick the news had reached");
        check(takes[0] > 200 && other_takes[0] == 0, "the owner chooses the server's takes under its modifiers");
    }
    check(distinct > 100, "the modifiers were at work");
    std::uint32_t moved = 0, known = 0;
    const auto pushed = [&](const Moves& m, std::uint32_t t) { const auto at = m.ticks.at(first_walker).find(t); return at != m.ticks.at(first_walker).end() && at->second.find("\"control\":0.0,") != std::string::npos; };
    for (std::uint32_t t = blast; t < end; ++t) moved += pushed(server, t) ? 1 : 0, known += pushed(server, t) && t >= blast + kArrives && pushed(*std::ranges::find(notes, &host.client(0), &Moves::session), t) ? 1 : 0;
    std::printf("    the blast took the control of the server's walker for %u ticks, of its owner's for %u once the news was there\n", moved, known);
    check(moved >= 44 && moved <= 46 && known > 3, "a blast the server made shows on its owner's client in the tick it is at");
    check(host.client(2).client()->connection_id() != first_walker, "the last client watched the limp of another");
}
JAGE_TEST(carrier, movement_modifiers_are_the_same_at_the_same_tick_on_every_side) { modifiers_course(NetGhostMode::Predicted); }
JAGE_TEST(carrier, a_client_that_only_watches_a_walker_gets_its_signals_once) { modifiers_course(NetGhostMode::OwnerPredicted); }
JAGE_TEST(carrier, signals_come_once_where_the_server_sends_every_third_tick) { for (const NetGhostMode others : {NetGhostMode::Predicted, NetGhostMode::OwnerPredicted}) modifiers_course(others, 20); }

// A walker thrown down, on one side of the line: as a tick was first played there, and as it stands after every correction.
struct Down {
    bool limp = false, rising = false, fell = false;
    float control = 1, push = 0;
    bool operator==(const Down&) const = default;
};
struct Falls {
    Session* session = nullptr;
    std::map<std::int32_t, std::map<std::uint32_t, Down>> first, last;
};
constexpr std::uint64_t kThrown = 0xA6;
bool g_throws = false;
void note_falls(ecs::World& w, const sim::Tick&, void* user) {
    auto& s = *static_cast<Falls*>(user);
    const NetTick at = s.session->server() ? s.session->server()->tick() : predicted_tick(w);
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MoveModifiers>(), ecs::type_id<animation::PhysicalAnimation>(), ecs::type_id<NetOwner>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
        const auto& body = *w.get_read<animation::PhysicalAnimation>(e);
        const auto& moves = *w.get_read<animation::MoveModifiers>(e);
        const Down now{body.limp, body.rising, std::ranges::any_of(moves.active, [](const animation::ActiveModifier& a) { return a.fell; }), moves.pace.control, animation::length(moves.pace.push)};
        const std::int32_t walker = w.get_read<NetOwner>(e)->connection;
        s.first[walker].emplace(at.value, now);
        s.last[walker][at.value] = now;
    }
}
// The part of the bodies at rest, which the server alone steps: the figure rises as it is asked to and stands half a second later.
void bodies_rest(ecs::World& w, const sim::Tick&, void*) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::PhysicalAnimation>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
        auto& body = *w.get<animation::PhysicalAnimation>(e);
        if (body.limp && body.get_up) body.limp = body.get_up = false, body.rising = true, body.rise_ticks = 0, ++body.rise_serial;
        else if (body.rising && ++body.rise_ticks >= 30) body.rising = false;
    }
}
// Bug: whether a figure lies came from the server alone while its fall was predicted, so on its owner's side it stood up and fell again a round trip later.
JAGE_TEST(carrier, a_fall_holds_on_the_side_that_foresaw_it_and_on_the_one_that_heard_of_it) {
    matching_rig::register_assets();
    core::json::Value v;
    core::json::ParseError error;
    std::vector<std::string> issues;
    animation::MoveModifier thrown;
    check(core::json::parse(R"({"format":"jage-move-modifier","name":"thrown","in":0,"hold":"parts","out":0,"parts":[{"kind":"stagger","way":1,"seconds":0.5},{"kind":"fall","after":0.25,"down":1.2}]})", v, error) &&
          animation::modifier_from_json(v, thrown, issues) && issues.empty(), "the modifier is read");
    animation::register_modifier(kThrown, thrown);
    g_courses.clear(), g_pressed.clear();
    g_forward = 0, g_view = 0, g_presses = 0, g_throws = false;
    std::array<Matches, 2> matches;
    std::array<Falls, 2> notes;
    for (Matches& m : matches) m.modifiers = m.bodies = true;
    std::size_t installed = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 1;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [&](Session& s) {
        const std::size_t i = installed++;
        install_course(s, false, false, false, false, &matches.at(i), 0, NetGhostMode::Predicted);
        notes.at(i).session = &s;
        add(s, "course.falls", sim::Group::Predicted, INT_MAX, &note_falls, &notes.at(i));
        // a press throws the walker down, in the same tick with its player and on the server; `g_throws` does it on the server alone
        add(s, "course.press", sim::Group::Predicted, -1050, [](ecs::World& w, const sim::Tick&, void*) {
            ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MoveModifiers>(), ecs::type_id<CharacterCommand>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            std::vector<ecs::Entity> hit;
            for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) if (w.get_read<CharacterCommand>(e)->jump.count > 0) hit.push_back(e);
            for (const auto e : hit) (void)animation::react(w, e, kThrown, {0, 0, -1});
        }, nullptr);
        if (s.server() == nullptr) return;
        add(s, "course.blast", sim::Group::Simulation, 3, [](ecs::World& w, const sim::Tick&, void*) {
            if (!std::exchange(g_throws, false)) return;
            ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<animation::MoveModifiers>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            std::vector<ecs::Entity> hit;
            for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) hit.push_back(e);
            for (const auto e : hit) (void)animation::react(w, e, kThrown, {0, 0, -1});
        }, nullptr);
        add(s, "course.rest", sim::Group::LateSimulation, 0, &bodies_rest, nullptr);
    };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    (void)host.set_profile(0, way, way);
    const auto go = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            now += kFrame;
            host.update(now);
        }
    };
    g_forward = 1;
    go(120);
    const std::int32_t walker = host.client(0).client()->connection_id();
    Falls& server = *std::ranges::find(notes, &host.server(), &Falls::session);
    Falls& client = *std::ranges::find(notes, &host.client(0), &Falls::session);
    constexpr std::uint32_t kArrives = 24;  // the ticks until its owner knows what the server alone did
    for (const bool foreseen : {true, false}) {
        const std::uint32_t begin = host.server().server()->tick().value;
        if (foreseen) ++g_presses;
        else g_throws = true;
        go(300);
        const auto& there = server.last[walker];
        const auto same = [&](std::map<std::int32_t, std::map<std::uint32_t, Down>>& here, std::uint32_t t) {
            const auto a = here[walker].find(t);
            const auto b = there.find(t);
            return a != here[walker].end() && b != there.end() && a->second == b->second;
        };
        std::uint32_t down = 0, rises = 0, stands = 0;
        for (auto it = there.lower_bound(begin); it != there.end(); ++it) {
            if (down == 0 && it->second.limp) down = it->first;
            if (down != 0 && rises == 0 && it->second.rising) rises = it->first;
            if (rises != 0 && stands == 0 && !it->second.rising) stands = it->first;
        }
        check(down != 0 && rises > down + 30 && stands > rises, "the server's walker falls, lies, rises and stands");
        std::uint32_t first_else = 0, last_else = 0, gets_up = 0, compared = 0;
        bool lay = false;
        for (std::uint32_t t = foreseen ? down : std::max(down, begin + kArrives); t < rises; ++t) {
            const bool limp = client.first[walker][t].limp;
            first_else += same(client.first, t) ? 0 : 1, ++compared;
            last_else += same(client.last, t) ? 0 : 1;
            gets_up += lay && !limp ? 1 : 0;
            lay = limp;
        }
        for (std::uint32_t t = rises; t < stands + 60; ++t) last_else += same(client.last, t) ? 0 : 1;
        std::printf("    %s: the server's walker lies from tick %u, rises at %u and stands at %u; its owner played %u of %u ticks between them another way and stood up %u times, %u are another after the news\n",
                    foreseen ? "foreseen" : "made by the server", down - begin, rises - begin, stands - begin, first_else, compared, gets_up, last_else);
        check(compared > 15 && first_else == 0 && gets_up == 0, "who lies on the server lies with its owner in the same tick");
        check(last_else == 0, "and what is not foreseen is the server's once the news is there");
    }
}

// Half way from 170 to -170 degrees a remote body stands at 180, not at 0.
JAGE_TEST(carrier, an_angle_is_drawn_the_short_way_round_between_two_snapshots) {
    const Program* p = replicated_program(ecs::type_id<character::ThirdPerson>());
    check(p != nullptr, "a third-person body has a program");
    if (p == nullptr) return;
    character::ThirdPerson a{}, b{}, mid{};
    a.body_turn = 170, b.body_turn = -170;
    std::vector<std::uint8_t> from, to, out;
    capture(*p, &a, from);
    capture(*p, &b, to);
    for (const float t : {0.25f, 0.5f, 0.75f}) {
        interpolate(*p, from.data(), to.data(), t, 10, out);
        restore(*p, out.data(), &mid);
        check(std::abs(std::remainder(mid.body_turn - (170 + 20 * t), 360.0f)) < 0.01f, "the short way round");
    }
}

// The same crossing by a mantle clip: the owner starts it on its own tick, the server's change in its middle replays it from the
// restored action, animator and warp, and the observer's copy plays the action while its snapshots alone move it.
JAGE_TEST(carrier, a_predicted_traversal_by_clips_replays_and_the_observer_plays_it_where_the_snapshots_are) {
    traversal_rig::register_assets();
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_course(s, true, true, true); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    for (int i = 0; i < 120; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& peer = host.client(1).world();
    auto& server = host.server().world();
    const auto mine = first<character::ThirdPerson>(owner, true);
    const auto remote = theirs(peer);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the walker"); return; }
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t before = client.stats().corrections;
    g_forward = 1;
    ++g_presses;
    bool predicted = false, matched = true, observed = false, landed = false;
    std::uint64_t during = 0;
    float fastest = 0;
    schema::Vec3 last = peer.get_read<scene::Transform>(remote)->position;
    for (int i = 0; i < 180; ++i) {
        now += kFrame;
        host.update(now);
        const auto& p = *owner.get_read<animation::TraversalState>(mine);
        const auto& s = *server.get_read<animation::TraversalState>(body);
        if (p.active) {
            g_forward = 0;
            predicted = true;
            during = client.stats().corrections - before;
            if (s.active) matched = matched && p.action == s.action && p.state == s.state && distance(p.edge, s.edge) < 1e-4;
        }
        landed = landed || s.landed;
        const auto& seen = *peer.get_read<animation::TraversalState>(remote);
        observed = observed || (seen.active && seen.action == animation::TraversalAction::Mantle && seen.state < 0);
        const schema::Vec3 at = peer.get_read<scene::Transform>(remote)->position;
        fastest = std::max(fastest, distance(at, last));
        last = at;
    }
    scene::Transform simulated = *owner.get_read<scene::Transform>(mine);
    (void)client.simulated_pose(mine, simulated);
    const auto at = server.get_read<scene::Transform>(body)->position;
    std::printf("    %llu corrections in the action; owner %.4f m and observer %.4f m off the server, on the shelf at %.4f m; the observer's longest frame %.3f m\n", static_cast<unsigned long long>(during),
                static_cast<double>(distance(simulated.position, at)), static_cast<double>(distance(last, at)), static_cast<double>(at.y), static_cast<double>(fastest));
    check(predicted && landed && !server.get_read<animation::TraversalState>(body)->active && !owner.get_read<animation::TraversalState>(mine)->active, "the owner predicted the action and both ended it");
    check(!g_courses.empty() && g_courses[0]->bonuses >= 1 && during == 1, "one server change inside the action costs one correction: the replay matches");
    check(matched, "action, state and edge match the server's while both run it");
    check(std::abs(at.y - 1.31f) < 0.05f && distance(simulated.position, at) < 0.01f, "the replayed action ends on the shelf where the server's does");
    check(observed && distance(last, at) < 0.05f && fastest < 0.2f, "the observer plays the action and never leaves the snapshots' path");
}

// Each client has a floating origin of its own and the server none: the owner predicts both kinds of crossing over 50 ms each way
// without a correction, also when its origin moves in the middle, and all three worlds end at one place.
JAGE_TEST(carrier, an_owner_with_an_origin_of_its_own_predicts_its_crossings_without_corrections) {
    if (!schema::find_type("ThirdPerson")) { check(false, "third-person ghost schema registered"); return; }
    traversal_rig::register_assets();
    for (const bool clips : {false, true})
        for (const bool moves : {false, true}) {
            g_courses.clear();
            g_pressed.clear();
            g_forward = 0;
            g_presses = 0;
            std::int64_t now = 0;
            std::vector<std::unique_ptr<geo::FloatingOrigin>> origins;
            LocalHostOptions options;
            options.clients = 2;
            options.profile = "none";
            options.server.world_space = scene::WorldSpace::Flat;
            options.clock = [&now] { return now; };
            options.setup = [&](Session& s) {
                install_course(s, true, false, clips, false, nullptr, 0, NetGhostMode::OwnerPredicted, true);
                if (s.client() != nullptr) origins.push_back(geo::FloatingOrigin::flat(s.simulation(), origins.empty() ? schema::Vec3d{300, 0, -200} : schema::Vec3d{-500, 0, 100}, 5000.0));
            };
            LocalHost host(options);
            net::SimProfile way;
            way.latency_ms = 50;
            for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
            for (int i = 0; i < 150; ++i) { now += kFrame; host.update(now); }
            auto& owner = host.client(0).world();
            auto& peer = host.client(1).world();
            auto& server = host.server().world();
            const auto mine = first<character::ThirdPerson>(owner, true);
            const auto remote = theirs(peer);
            const auto body = owned_by(server, host.client(0).client()->connection_id());
            if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the walker"); return; }
            const auto running = [&](ecs::World& w, ecs::Entity e) {
                return clips ? w.get_read<animation::TraversalState>(e)->active : w.get_read<character::ThirdPerson>(e)->traversal != character::TraversalKind::None;
            };
            const std::uint64_t before = host.client(0).client()->stats().corrections;
            g_forward = 1;
            ++g_presses;
            int crossed = 0;
            double apart = 0;
            for (int i = 0; i < 200; ++i) {
                now += kFrame;
                host.update(now);
                if (!running(owner, mine)) continue;
                g_forward = 0;
                if (++crossed == 15 && moves) origins[0]->request({1300, 0, 800});
                if (!running(server, body)) continue;
                const auto& p = *owner.get_read<character::ThirdPerson>(mine);
                const auto& s = *server.get_read<character::ThirdPerson>(body);
                apart = std::max({apart, distance(p.start, s.start), distance(p.destination, s.destination)});
                if (clips) apart = std::max(apart, distance(owner.get_read<animation::TraversalState>(mine)->edge, server.get_read<animation::TraversalState>(body)->edge));
            }
            const std::uint64_t corrections = host.client(0).client()->stats().corrections - before;
            const schema::Vec3d at = server.get_read<scene::WorldPosition>(body)->ecef;
            const double owner_off = distance(owner.get_read<scene::WorldPosition>(mine)->ecef, at), observer_off = distance(peer.get_read<scene::WorldPosition>(remote)->ecef, at);
            std::printf("    %s%s: %d frames, %llu corrections, places %.3f mm apart; owner %.3f mm and observer %.3f mm off the server, on the shelf at %.4f m\n", clips ? "by clip" : "built in",
                        moves ? ", origin moved" : "", crossed, static_cast<unsigned long long>(corrections), apart * 1000, owner_off * 1000, observer_off * 1000, at.y);
            check(crossed > 15 && !running(server, body) && std::abs(at.y - 1.31) < 0.05, "the crossing ends on the shelf");
            check(corrections == 0 && apart < 0.01, "the owner's places are the server's");
            check(owner_off < 0.01 && observer_off < 0.05, "all three worlds end at one place");
        }
}

// The owner picks a point of the ground in its own frame and has a floating origin, the server none: the body walks to that place of the
// world on both sides without a correction, also when the owner's origin moves on the way.
JAGE_TEST(carrier, a_click_walks_to_the_picked_place_for_an_owner_with_an_origin_of_its_own) {
    for (const bool moves : {false, true}) {
        g_courses.clear();
        std::int64_t now = 0;
        int ticks = 0;
        std::unique_ptr<geo::FloatingOrigin> origin;
        LocalHostOptions options;
        options.clients = 1;
        options.profile = "none";
        options.server.world_space = scene::WorldSpace::Flat;
        options.clock = [&now] { return now; };
        options.setup = [&](Session& session) {
            ecs::World& w = session.world();
            const ecs::Entity floor = w.create<scene::Transform, scene::WorldPosition, physics::Collider>();
            w.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
            w.get<scene::WorldPosition>(floor)->ecef = {0, -0.5, 0};
            w.get<physics::Collider>(floor)->size = {40, 1, 40};
            const ecs::Entity walker = w.create<scene::Transform, scene::WorldPosition, physics::CharacterMotor, CharacterCommand, character::TopDown, TopDownInput, NetAutoCommandTarget, NetOwner>();
            const GhostConfig config{.name = "course.walker", .mode = NetGhostMode::OwnerPredicted};
            if (ServerReplication* sr = session.server()) {
                (void)sr->register_prefab(walker, config);
                auto s = std::make_unique<Course>();
                s->session = &session;
                s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
                add(session, "course.staff", sim::Group::Simulation, 0, &staff, s.get());
                g_courses.push_back(std::move(s));
            } else if (ClientReplication* cr = session.client()) {
                (void)cr->register_prefab(walker, config);
                w.add(cr->connection(), ecs::type_id<NetInGame>());
                origin = geo::FloatingOrigin::flat(session.simulation(), schema::Vec3d{300, 0, -200}, 5000.0);
                add(session, "course.click", sim::Group::Input, 0, [](ecs::World& world, const sim::Tick&, void* user) {
                    int& n = *static_cast<int*>(user);
                    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<TopDownInput>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
                    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
                        auto& in = *world.get<TopDownInput>(e);
                        in.move_to.count = ++n == 60 ? 1u : 0u;
                        if (n != 60) continue;
                        const schema::Vec3 at = world.get_read<scene::Transform>(e)->position;
                        in.target_point = scene::to_world(world, {at.x, at.y, at.z + 6});
                    }
                }, &ticks);
            }
        };
        LocalHost host(options);
        net::SimProfile way;
        way.latency_ms = 50;
        (void)host.set_profile(0, way, way);
        for (int i = 0; i < 60; ++i) { now += kFrame; host.update(now); }
        auto& owner = host.client(0).world();
        auto& server = host.server().world();
        const auto mine = first<character::TopDown>(owner, true);
        const auto body = owned_by(server, host.client(0).client()->connection_id());
        if (!owner.alive(mine) || !server.alive(body)) { check(false, "client and server have the walker"); return; }
        const schema::Vec3d from = server.get_read<scene::WorldPosition>(body)->ecef;
        const std::uint64_t before = host.client(0).client()->stats().corrections;
        int walked = 0, compared = 0;
        schema::Vec3d goal{};
        double goal_error = 0;
        for (int i = 0; i < 300; ++i) {
            now += kFrame;
            host.update(now);
            const auto& predicted = *owner.get_read<character::TopDown>(mine);
            if (!predicted.has_destination) continue;
            if (++walked == 1) goal = predicted.destination;
            if (walked == 20 && moves) origin->request({1300, 0, 800});
            const auto& authoritative = *server.get_read<character::TopDown>(body);
            if (authoritative.has_destination && (!moves || origin->state().ecef.x == 1300)) {
                ++compared;
                goal_error = std::max({goal_error, distance(predicted.destination, goal), distance(authoritative.destination, goal)});
            }
        }
        const std::uint64_t corrections = host.client(0).client()->stats().corrections - before;
        const schema::Vec3d at = server.get_read<scene::WorldPosition>(body)->ecef, seen = owner.get_read<scene::WorldPosition>(mine)->ecef;
        std::printf("    %s: %d frames on the way, %llu corrections, the server's body went (%.3f, %.3f) of (0, 6), the owner's ends %.4f m off it\n", moves ? "origin moved" : "origin stands", walked,
                    static_cast<unsigned long long>(corrections), at.x - from.x, at.z - from.z, distance(seen, at));
        std::printf("    %d frames with both goals active, maximum distance from the original goal %.6f m\n", compared, goal_error);
        check(compared > 0 && goal_error == 0, "owner and server keep the same world goal throughout the walk");
        check(walked > 40 && std::abs(at.x - from.x) < 0.05 && std::abs(at.z - from.z - 6) < 0.25, "the server's body stands where the owner clicked");
        check(corrections == 0 && distance(seen, at) < 0.01, "the owner predicted the way");
    }
}

namespace {

constexpr std::uint64_t kDistAvatar = 0x7d81, kDistIdle = 0x7d82, kDistStop = 0x7d83, kDistPivot = 0x7d84, kDistGraph = 0x7d85;

void register_distance_rig() {
    namespace an = animation;
    static bool done = false;
    if (done) return;
    done = true;
    an::link_animation_components();
    an::Avatar av;
    av.skeleton = traversal_rig::biped();
    an::register_avatar(kDistAvatar, av);
    const auto make_clip = [&](const char* name, bool loop, const char* marker, float at, auto motion_z) {
        an::Clip c = traversal_rig::travel_clip(av.skeleton, name, 2.0f);
        c.settings.loop = loop;
        c.markers.clear();
        if (marker != nullptr) c.markers.push_back({at, marker});
        c.motion.resize(31);
        for (std::size_t i = 0; i < c.motion.size(); ++i) {
            const float t = static_cast<float>(i) / 30.0f;
            c.motion[i] = {{0, 0, motion_z(t)}, {}};
        }
        return c;
    };
    an::register_clip(kDistIdle, make_clip("DistIdle", true, nullptr, 0, [](float t) { return 2.0f * t; }));
    an::register_clip(kDistStop, make_clip("DistStop", false, "stop", 0.8f, [](float t) { return 3.0f * t; }));
    an::register_clip(kDistPivot, make_clip("DistPivot", false, "pivot", 0.5f, [](float t) { return 2.0f - 4.0f * std::abs(t - 0.5f); }));
    an::Graph g;
    g.name = "DistancePred";
    g.parameters.push_back({"Mode", an::ParameterType::Float, 0.0f});
    an::Layer l;
    l.name = "Base Layer";
    an::Machine m;
    m.name = l.name;
    m.path = l.name;
    struct StateSpec { std::uint64_t clip; const char* name; const char* mode; };
    const StateSpec specs[] = {{kDistIdle, "Idle", ""}, {kDistStop, "Stop", "stop"}, {kDistPivot, "Pivot", "pivot"}};
    for (const StateSpec& sp : specs) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(sp.clip));
        g.motions.push_back(an::Motion{sp.name, id, an::BlendType::Simple1D, {}, {}, -1, -1, {}, 0, 1, true});
        an::State st;
        st.name = sp.name;
        st.path = std::string("Base Layer.") + sp.name;
        st.motion = static_cast<int>(g.motions.size() - 1);
        st.distance = sp.mode;
        m.states.push_back(static_cast<int>(l.states.size()));
        l.states.push_back(st);
    }
    const auto add_edge = [&](int from, const char* dst, std::vector<an::Condition> conds) {
        an::Transition tr;
        tr.destination = std::string("Base Layer.") + dst;
        tr.conditions = std::move(conds);
        tr.duration = 0.0f;
        l.states[static_cast<std::size_t>(from)].transitions.push_back(std::move(tr));
    };
    add_edge(0, "Stop", {{an::ConditionMode::Greater, "Mode", 0.5f, -1}, {an::ConditionMode::Less, "Mode", 1.5f, -1}});
    add_edge(0, "Pivot", {{an::ConditionMode::Greater, "Mode", 1.5f, -1}});
    add_edge(1, "Idle", {{an::ConditionMode::Less, "Mode", 0.5f, -1}});
    add_edge(1, "Pivot", {{an::ConditionMode::Greater, "Mode", 1.5f, -1}});
    add_edge(2, "Idle", {{an::ConditionMode::Less, "Mode", 0.5f, -1}});
    add_edge(2, "Stop", {{an::ConditionMode::Greater, "Mode", 0.5f, -1}, {an::ConditionMode::Less, "Mode", 1.5f, -1}});
    m.default_state = 0;
    l.machines.push_back(m);
    g.layers.push_back(l);
    an::Graph resolved;
    std::vector<std::string> issues;
    (void)an::graph_from_json(an::graph_to_json(g), resolved, issues);
    an::register_graph(kDistGraph, resolved);
}

void install_distance_course(Session& session) {
    ecs::World& w = session.world();
    const ecs::Entity floor = w.create<scene::Transform, physics::Collider>();
    w.get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    w.get<physics::Collider>(floor)->size = {120, 1, 120};
    const ecs::Entity walker = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand, CharacterBonus, character::ThirdPerson,
                                        character::ThirdPersonInput, animation::Animator, animation::AnimatorState, animation::RootMotion,
                                        animation::CapsuleMotion, animation::DistanceMatch, NetAutoCommandTarget, NetOwner>();
    auto& anim = *w.get<animation::Animator>(walker);
    anim.graph.id = kDistGraph;
    anim.avatar.id = kDistAvatar;
    anim.apply_root_motion = true;
    anim.root_motion_mode = animation::RootMotionMode::Expose;
    std::vector<ecs::Entity> roots;
    ecs::Query all(w, ecs::QueryDesc{{ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (auto& chunk : all.chunks()) roots.insert(roots.end(), chunk.entities().begin(), chunk.entities().end());
    for (const ecs::Entity e : roots) {
        const schema::Vec3 at = w.get_read<scene::Transform>(e)->position;
        (void)w.add(e, ecs::type_id<scene::WorldPosition>());
        w.get<scene::WorldPosition>(e)->ecef = scene::to_world(w, at);
    }
    const GhostConfig config{.name = "course.walker", .mode = NetGhostMode::OwnerPredicted};
    if (ServerReplication* sr = session.server()) {
        (void)sr->register_prefab(walker, config);
        auto s = std::make_unique<Course>();
        s->session = &session;
        s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
        s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<character::ThirdPerson>(), ecs::type_id<CharacterBonus>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        add(session, "course.staff", sim::Group::Simulation, 0, &staff, s.get());
        g_courses.push_back(std::move(s));
    } else if (ClientReplication* cr = session.client()) {
        (void)cr->register_prefab(walker, config);
        w.add(cr->connection(), ecs::type_id<NetInGame>());
        add(session, "course.drive", sim::Group::Input, 0, &drive, g_pressed.emplace_back(std::make_unique<std::uint32_t>(g_presses)).get());
    }
    add(session, "course.dist_mode", sim::Group::Predicted, -1050, [](ecs::World& world, const sim::Tick&, void*) {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<CharacterCommand>(), ecs::type_id<character::ThirdPerson>(), ecs::type_id<animation::AnimatorState>(), ecs::type_id<NetGhost>()},
                                           {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
            const auto& cmd = *world.get_read<CharacterCommand>(e);
            const auto& tp = *world.get_read<character::ThirdPerson>(e);
            auto& st = *world.get<animation::AnimatorState>(e);
            if (st.parameters.empty()) continue;
            const float speed = std::hypot(tp.velocity.x, tp.velocity.z);
            if (cmd.y < -0.5f) st.parameters[0] = 2.0f;
            else if (cmd.y == 0.0f && (speed > 0.05f || st.parameters[0] == 1.0f)) st.parameters[0] = 1.0f;
            else st.parameters[0] = 0.0f;
        }
    }, nullptr);
}

}  // namespace

// An owner with its own floating origin (and optional mid-clip shifts) predicts both a distance-matched stop and pivot over 50 ms each way without corrections.
JAGE_TEST(carrier, an_owner_with_an_origin_of_its_own_predicts_distance_matched_stop_and_pivot_without_corrections) {
    if (!schema::find_type("ThirdPerson") || !schema::find_type("DistanceMatch")) { check(false, "third-person and distance-match schemas registered"); return; }
    register_distance_rig();
    for (const bool moves : {false, true}) {
        g_courses.clear();
        g_pressed.clear();
        g_forward = 0;
        g_presses = 0;
        std::int64_t now = 0;
        std::vector<std::unique_ptr<geo::FloatingOrigin>> origins;
        LocalHostOptions options;
        options.clients = 2;
        options.profile = "none";
        options.server.world_space = scene::WorldSpace::Flat;
        options.clock = [&now] { return now; };
        options.setup = [&](Session& s) {
            install_distance_course(s);
            if (s.client() != nullptr)
                origins.push_back(geo::FloatingOrigin::flat(s.simulation(), origins.empty() ? schema::Vec3d{300, 15, -200} : schema::Vec3d{-500, -10, 100}, 5000.0));
        };
        LocalHost host(options);
        net::SimProfile way;
        way.latency_ms = 50;
        for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
        for (int i = 0; i < 150; ++i) { now += kFrame; host.update(now); }
        auto& owner = host.client(0).world();
        auto& peer = host.client(1).world();
        auto& server = host.server().world();
        const auto mine = first<animation::DistanceMatch>(owner, true);
        const auto remote = theirs(peer);
        const auto body = owned_by(server, host.client(0).client()->connection_id());
        if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the distance-matched walker"); return; }
        const std::uint64_t before = host.client(0).client()->stats().corrections;
        int stop_ticks = 0, pivot_in = 0, pivot_out = 0;
        float stop_end = 0, pivot_end = 0;
        double apart = 0;
        const auto step_and_sample = [&](int count, int phase_id) {
            for (int i = 0; i < count; ++i) {
                now += kFrame;
                host.update(now);
                const auto& pm = *owner.get_read<animation::DistanceMatch>(mine);
                const auto& sm = *server.get_read<animation::DistanceMatch>(body);
                if (phase_id == 1 && pm.state == 1) {
                    ++stop_ticks;
                    stop_end = std::max(stop_end, pm.sample_time);
                    if (moves && stop_ticks == 6) origins[0]->request({1300, 25, 800});
                }
                if (phase_id == 2 && pm.state == 2) {
                    if (!pm.leaving) ++pivot_in;
                    else {
                        ++pivot_out;
                        if (moves && pivot_out == 5) origins[0]->request({-400, -15, 1900});
                        if (sm.state == 2 && sm.leaving) apart = std::max(apart, distance(pm.point, sm.point));
                    }
                    pivot_end = std::max(pivot_end, pm.sample_time);
                }
            }
        };
        g_forward = 1;
        step_and_sample(60, 0);
        g_forward = 0;
        step_and_sample(60, 1);
        {
            const auto& pm = *owner.get_read<animation::DistanceMatch>(mine);
            const auto& sm = *server.get_read<animation::DistanceMatch>(body);
            apart = std::max({apart, distance(pm.point, sm.point), distance(pm.previous_position, sm.previous_position)});
        }
        g_forward = 1;
        step_and_sample(60, 0);
        g_forward = -1;
        step_and_sample(80, 2);
        g_forward = 0;
        step_and_sample(70, 0);
        const std::uint64_t corrections = host.client(0).client()->stats().corrections - before;
        const schema::Vec3d at = server.get_read<scene::WorldPosition>(body)->ecef;
        const double owner_off = distance(owner.get_read<scene::WorldPosition>(mine)->ecef, at);
        const double observer_off = distance(peer.get_read<scene::WorldPosition>(remote)->ecef, at);
        std::printf("    distance match%s: stop %d ticks (t %.3f s), pivot %d in / %d out (t %.3f s), %llu corrections, places %.3f mm apart, owner %.3f mm / observer %.3f mm\n",
                    moves ? ", origin moved" : "", stop_ticks, static_cast<double>(stop_end), pivot_in, pivot_out, static_cast<double>(pivot_end),
                    static_cast<unsigned long long>(corrections), apart * 1000.0, owner_off * 1000.0, observer_off * 1000.0);
        check(stop_ticks >= 10 && stop_end > 0.7f, "the owner runs the distance-matched stop to its marker");
        check(pivot_in >= 5 && pivot_out >= 10 && pivot_end > 0.55f, "the owner runs the distance-matched pivot through reversal");
        check(corrections == 0 && apart < 0.01, "owner and server agree on distance-match places with zero corrections");
        check(owner_off < 0.01 && observer_off < 0.05, "all three worlds end at one place");
    }
    g_forward = 0;
}

// A prefab that climbs without the action's state on it is named at the registration, one that has it is not.
JAGE_TEST(carrier, a_prefab_that_climbs_without_its_state_is_named) {
    std::string said;
    core::set_diagnostic_listener([](const core::Diagnostic& d, void* user, void*) { if (d.severity == core::Severity::Warning) static_cast<std::string*>(user)->append(d.message); }, &said, nullptr);
    std::int64_t now = 0;
    for (const bool complete : {true, false}) {
        said.clear();
        LocalHostOptions options;
        options.clients = 1;
        options.clock = [&now] { return now; };
        options.setup = [&](Session& s) {
            const ecs::Entity e = s.world().create<scene::Transform, physics::CharacterMotor, animation::Animator, animation::Traversal, animation::AnimatorState>();
            if (complete) for (const ecs::TypeId t : {ecs::type_id<animation::MotionWarp>(), ecs::type_id<animation::TraversalState>()}) (void)s.world().add(e, t);
            const GhostConfig config{.name = "climber", .mode = NetGhostMode::OwnerPredicted};
            if (ServerReplication* sr = s.server()) (void)sr->register_prefab(e, config);
        };
        LocalHost host(options);
        const bool named = said.find("'climber' has a Traversal without MotionWarp, TraversalState") != std::string::npos;
        std::printf("    %s\n", said.empty() ? "nothing said" : said.c_str());
        check(named != complete, "only the prefab without the action's state is named");
    }
    core::set_diagnostic_listener(nullptr, nullptr, nullptr);
}

// A hand on a grip whose seconds the server sets while the game runs: the owner predicts the server's weights, through a correction too.
JAGE_TEST(carrier, a_predicted_interaction_runs_on_the_servers_seconds_through_a_correction) {
    traversal_rig::register_assets();
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 1;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_course(s, false, false, true); install_grip(s); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    (void)host.set_profile(0, way, way);
    for (int i = 0; i < 60; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& server = host.server().world();
    const ecs::Entity grip = host.server().server()->spawn(ghost_type("course.grip"), 0);
    if (!server.alive(grip)) { check(false, "the server spawns the grip"); return; }
    server.get<scene::Transform>(grip)->position = {0.3f, 1.2f, 0.4f};
    for (int i = 0; i < 30; ++i) { now += kFrame; host.update(now); }
    auto& seconds = *server.get<animation::InteractionTarget>(grip);
    seconds.reach = 0.8f;
    seconds.hold = 0.4f;
    seconds.release = 0.6f;
    for (int i = 0; i < 30; ++i) { now += kFrame; host.update(now); }
    const auto mine = first<character::ThirdPerson>(owner, true);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !server.alive(body)) { check(false, "the client owns the walker"); return; }
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t before = client.stats().corrections;
    ++g_presses;
    std::vector<float> weights[2];
    const auto note = [](ecs::World& w, ecs::Entity e, std::vector<float>& out) {
        const auto& active = w.get_read<animation::Interactions>(e)->active;
        const float weight = active.empty() ? 0 : active[0].weight;
        if (out.empty() ? weight > 0 : weight != out.back()) out.push_back(weight);
    };
    for (int i = 0; i < 180; ++i) {
        if (i == 40) server.get<physics::CharacterMotor>(body)->planar_velocity.z += 2.5f;  // in the reach, unknown to the client
        now += kFrame;
        host.update(now);
        note(owner, mine, weights[0]);
        note(server, body, weights[1]);
    }
    const std::uint64_t corrections = client.stats().corrections - before;
    std::printf("    %llu corrections; %zu weights on the owner, %zu on the server, the highest %.3f and %.3f\n", static_cast<unsigned long long>(corrections), weights[0].size(), weights[1].size(),
                weights[0].empty() ? 0.0 : static_cast<double>(*std::max_element(weights[0].begin(), weights[0].end())), weights[1].empty() ? 0.0 : static_cast<double>(*std::max_element(weights[1].begin(), weights[1].end())));
    check(corrections >= 1, "the shove costs a correction inside the reach");
    check(weights[1].size() > 30 && weights[0] == weights[1], "the owner shows the server's weights tick for tick");
    check(owner.get_read<animation::Interactions>(mine)->active.empty() && server.get_read<animation::Interactions>(body)->active.empty(), "both let go");
}

// Both clients' walkers climb an authored volume 100 ms ahead of the server, which raises each one's speed once on the way up: one correction for its owner,
// and the replay ends where the server does.
JAGE_TEST(carrier, a_climb_volume_replays_as_the_server_steps_it) {
    if (!schema::find_type("CharacterVolume")) { check(false, "the volume's schema is registered"); return; }
    g_courses.clear();
    g_pressed.clear();
    g_forward = 0;
    g_presses = 0;
    std::int64_t now = 0;
    LocalHostOptions options;
    options.clients = 2;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [](Session& s) { install_course(s, false, true, false, true); };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 50;
    for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
    const auto run = [&] { now += kFrame; host.update(now); };
    for (int i = 0; i < 120; ++i) run();
    auto& owner = host.client(0).world();
    auto& peer = host.client(1).world();
    auto& server = host.server().world();
    const auto mine = first<character::ThirdPerson>(owner, true);
    const auto remote = theirs(peer);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !peer.alive(remote) || !server.alive(body)) { check(false, "both clients see the walker"); return; }
    ClientReplication& client = *host.client(0).client();
    const std::uint64_t before = client.stats().corrections;
    g_forward = 1;
    bool climbed = false, mounted = false, observed = false;
    for (int i = 0; i < 400; ++i) {
        run();
        const auto& predicted = *owner.get_read<character::ThirdPerson>(mine);
        climbed |= predicted.traversal == character::TraversalKind::Region;
        if (climbed && predicted.traversal == character::TraversalKind::Climb) { mounted = true; g_forward = 0; }
        observed |= peer.get_read<character::ThirdPerson>(remote)->traversal == character::TraversalKind::Region;
    }
    scene::Transform simulated = *owner.get_read<scene::Transform>(mine);
    (void)client.simulated_pose(mine, simulated);
    const auto at = server.get_read<scene::Transform>(body)->position;
    const auto corrections = static_cast<unsigned long long>(client.stats().corrections - before);
    std::printf("    %llu corrections, %u bonus writes; owner %.5f m off the server, on top at %.4f m\n", corrections,
                g_courses.empty() ? 0u : g_courses[0]->bonuses, static_cast<double>(distance(simulated.position, at)), static_cast<double>(at.y));
    check(climbed && mounted && observed, "the owner climbs and mounts the top, the other client sees it climb");
    check(!g_courses.empty() && g_courses[0]->bonuses == 2 && corrections == 1, "one server change of each walker on the way up costs its owner one correction");
    check(std::abs(at.y - 5) < 0.05f && distance(simulated.position, at) < 0.01f, "both end on the floor at the top");
}

// The deck at 5 m/s drawn at 90 and 144 frames a second over a 30 Hz session: the deck, the own character on it and another player's move
// the same way every frame and stand still on the deck; every step is the one a client without drawing between steps takes.
JAGE_TEST(carrier, a_frame_between_two_steps_draws_the_deck_and_its_riders_evenly) {
    for (const double fps : {90.0, 144.0}) {
        std::vector<std::uint64_t> hashes[2];
        std::uint64_t corrections[2] = {};
        double worst[3] = {}, slid = 0;
        for (const bool between : {false, true}) {
            g_decks.clear();
            std::int64_t now = 0;
            LocalHostOptions o;
            o.clients = 2;
            o.profile = "none";
            o.clock = [&now] { return now; };
            o.client.draw_between_steps = between;
            o.setup = [&](Session& s) {
                install_deck(s, false);
                if (s.server() == nullptr) add(s, "carrier.hash", sim::Group::LateSimulation, INT_MAX - 1, &note_hash, &hashes[between ? 1 : 0]);
            };
            LocalHost host(o);
            net::SimProfile way;
            way.latency_ms = 50;
            for (std::size_t i = 0; i < host.client_count(); ++i) (void)host.set_profile(i, way, way);
            double frames = 0, last[3] = {}, on_last = 0;
            const auto frame = [&] { host.update(now = static_cast<std::int64_t>((frames += 1) * 1e9 / fps)); };
            while (frames < 8 * fps) frame();
            ecs::World& w = host.client(0).world();
            const ecs::Entity bodies[3] = {first<NetCarrier>(w, false), first<physics::CharacterMotor>(w, true), theirs(w)};
            check(w.alive(bodies[0]) && w.alive(bodies[1]) && w.alive(bodies[2]), "the deck and both characters on the client");
            if (!w.alive(bodies[0]) || !w.alive(bodies[1]) || !w.alive(bodies[2])) return;
            for (int f = 0; f < static_cast<int>(fps) * 4; ++f) {
                frame();
                double x[3];
                for (int i = 0; i < 3; ++i) x[i] = static_cast<double>(w.get_read<scene::Transform>(bodies[i])->position.x);
                if (f > 0 && between) {
                    for (int i = 0; i < 3; ++i) worst[i] = std::max(worst[i], std::fabs((x[i] - last[i]) * fps / static_cast<double>(kDeckSpeed) - 1));
                    slid = std::max(slid, std::fabs(x[1] - x[0] - on_last));
                }
                on_last = x[1] - x[0];
                std::copy(std::begin(x), std::end(x), std::begin(last));
            }
            corrections[between ? 1 : 0] = host.client(0).client()->stats().corrections;
        }
        std::printf("    %.0f frames a second: the way of a frame differs by at most %.3f %% (deck), %.3f %% (own character), %.3f %% (the other); the own one slides %.5f m on the deck; "
                    "%zu steps, %llu corrections\n",
                    fps, worst[0] * 100, worst[1] * 100, worst[2] * 100, slid, hashes[1].size(), static_cast<unsigned long long>(corrections[1]));
        check(worst[0] < 0.01 && worst[1] < 0.01 && worst[2] < 0.01, "deck and riders move the same way every frame, within one percent");
        check(slid < 0.001, "the own character stands still on the drawn deck");
        check(hashes[0].size() > 500 && hashes[0] == hashes[1] && corrections[0] == corrections[1], "both clients step the same worlds with the same corrections");
    }
}

JAGE_TEST(carrier, first_person_predicts_motion_look_and_authoritative_use_on_a_moving_carrier) {
    if (!schema::find_type("FirstPerson") || !schema::find_type("FirstPersonInput")) {
        check(false, "first-person ghost schema registered");
        return;
    }
    g_decks.clear();
    std::int64_t now = 0;
    int fp_ticks = 0;
    ecs::Entity srv_target{};
    LocalHostOptions options;
    options.clients = 1;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [&fp_ticks, &srv_target](Session& session) {
        ecs::World& w = session.world();
        const ecs::Entity deck = w.create<scene::Transform, physics::RigidBody, physics::Collider, NetCarrier>();
        w.get<physics::RigidBody>(deck)->motion = physics::MotionType::Kinematic;
        w.get<physics::Collider>(deck)->size = {12, 1, 12};
        const ecs::Entity walker = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand,
                                            character::FirstPerson, FirstPersonInput,
                                            NetAutoCommandTarget, NetOwner>();
        w.get<physics::CharacterMotor>(walker)->statics_only = false;
        const GhostConfig deck_config{.name = "carrier.deck", .mode = NetGhostMode::Interpolated};
        const GhostConfig walker_config{.name = "carrier.walker", .mode = NetGhostMode::OwnerPredicted};
        if (ServerReplication* sr = session.server()) {
            (void)sr->register_prefab(deck, deck_config);
            (void)sr->register_prefab(walker, walker_config);
            srv_target = w.create<scene::Transform, physics::Collider, character::UseTarget>();
            w.get<scene::Transform>(srv_target)->position = {0, 2.0f, 1.5f};
            w.get<physics::Collider>(srv_target)->size = {1.0f, 1.0f, 1.0f};
            w.get<character::UseTarget>(srv_target)->range = 6.0f;
            auto s = std::make_unique<Deck>();
            s->session = &session;
            s->turns = false;
            s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
            s->decks = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetCarrier>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            add(session, "carrier.crew", sim::Group::Simulation, 0, &crew, s.get());
            add(session, "carrier.move", sim::Group::Simulation, 1, &move, s.get());
            add(session, "carrier.target_follow", sim::Group::Simulation, 2,
                [](ecs::World& world, const sim::Tick&, void* user) {
                    const ecs::Entity t = *static_cast<const ecs::Entity*>(user);
                    const ecs::Entity w_ent = first<character::FirstPerson>(world, false);
                    if (world.alive(t) && world.alive(w_ent)) {
                        const auto p = world.get_read<scene::Transform>(w_ent)->position;
                        world.get<scene::Transform>(t)->position = {p.x, p.y + 1.4f, p.z + 2.0f};
                    }
                }, &srv_target);
            g_decks.push_back(std::move(s));
        } else if (ClientReplication* cr = session.client()) {
            (void)cr->register_prefab(deck, deck_config);
            (void)cr->register_prefab(walker, walker_config);
            w.add(cr->connection(), ecs::type_id<NetInGame>());
            add(session, "carrier.fp_input", sim::Group::Input, 0,
                [](ecs::World& world, const sim::Tick&, void* user) {
                    int& ticks = *static_cast<int*>(user);
                    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<FirstPersonInput>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
                    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
                        ++ticks;
                        auto& fp_in = *world.get<FirstPersonInput>(e);
                        fp_in.crouch = true;
                        fp_in.yaw = 0.0f;
                        fp_in.pitch = ticks >= 20 ? 12.0f : 0.0f;
                        fp_in.view_distance = -1.0f;
                        fp_in.toggle_view.count = (ticks == 30) ? 1u : 0u;
                        fp_in.use.count = (ticks == 40) ? 1u : 0u;
                        world.get<CharacterCommand>(e)->y = 0.2f;
                    }
                }, &fp_ticks);
        }
    };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 40;
    (void)host.set_profile(0, way, way);
    for (int i = 0; i < 240; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& server = host.server().world();
    const auto mine = first<character::FirstPerson>(owner, true);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !server.alive(body)) { check(false, "client and server first-person ghosts live"); return; }
    const auto* srv_fp = server.get_read<character::FirstPerson>(body);
    const auto* own_fp = owner.get_read<character::FirstPerson>(mine);
    const auto* srv_t = server.get_read<character::UseTarget>(srv_target);
    check(owner.has<NetPredicted>(mine), "first-person ghost is predicted on owner");
    check(srv_fp && own_fp && srv_fp->crouched && own_fp->crouched, "crouch replicates and predicts");
    check(srv_fp && std::abs(srv_fp->pitch - 12.0f) < 0.1f, "first-person look pitch reaches the server");
    check(srv_fp && !srv_fp->first_person && srv_fp->view_distance > srv_fp->crossover_distance, "hybrid view toggle replicates");
    check(srv_t && srv_t->uses == 1, "server counts UseTarget activation once");
    check(server.get_read<scene::Transform>(body)->position.x > 10.0f, "character rides the moving carrier");
}

JAGE_TEST(carrier, top_down_predicts_motion_click_and_authoritative_use_on_a_moving_carrier) {
    if (!schema::find_type("TopDown") || !schema::find_type("TopDownInput")) {
        check(false, "top-down ghost schema registered");
        return;
    }
    g_decks.clear();
    std::int64_t now = 0;
    int td_ticks = 0;
    ecs::Entity srv_target{};
    LocalHostOptions options;
    options.clients = 1;
    options.profile = "none";
    options.clock = [&now] { return now; };
    options.setup = [&td_ticks, &srv_target](Session& session) {
        ecs::World& w = session.world();
        const ecs::Entity deck = w.create<scene::Transform, physics::RigidBody, physics::Collider, NetCarrier>();
        w.get<physics::RigidBody>(deck)->motion = physics::MotionType::Kinematic;
        w.get<physics::Collider>(deck)->size = {12, 1, 12};
        const ecs::Entity walker = w.create<scene::Transform, physics::CharacterMotor, CharacterCommand,
                                            character::TopDown, TopDownInput,
                                            NetAutoCommandTarget, NetOwner>();
        w.get<physics::CharacterMotor>(walker)->statics_only = false;
        const GhostConfig deck_config{.name = "carrier.deck", .mode = NetGhostMode::Interpolated};
        const GhostConfig walker_config{.name = "carrier.walker", .mode = NetGhostMode::OwnerPredicted};
        if (ServerReplication* sr = session.server()) {
            (void)sr->register_prefab(deck, deck_config);
            (void)sr->register_prefab(walker, walker_config);
            srv_target = w.create<scene::Transform, physics::Collider, character::UseTarget>();
            w.get<scene::Transform>(srv_target)->position = {0, 1.5f, 1.5f};
            w.get<physics::Collider>(srv_target)->size = {1.0f, 1.6f, 1.0f};
            w.get<character::UseTarget>(srv_target)->range = 6.0f;
            auto s = std::make_unique<Deck>();
            s->session = &session;
            s->turns = false;
            s->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
            s->decks = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetCarrier>(), ecs::type_id<scene::Transform>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            s->walkers = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
            add(session, "carrier.crew", sim::Group::Simulation, 0, &crew, s.get());
            add(session, "carrier.move", sim::Group::Simulation, 1, &move, s.get());
            add(session, "carrier.td_target_follow", sim::Group::Simulation, 2,
                [](ecs::World& world, const sim::Tick&, void* user) {
                    const ecs::Entity t = *static_cast<const ecs::Entity*>(user);
                    const ecs::Entity d = first<NetCarrier>(world, false);
                    if (world.alive(t) && world.alive(d)) {
                        const auto p = world.get_read<scene::Transform>(d)->position;
                        world.get<scene::Transform>(t)->position = {p.x, p.y + 1.0f, p.z + 1.5f};
                    }
                }, &srv_target);
            g_decks.push_back(std::move(s));
        } else if (ClientReplication* cr = session.client()) {
            (void)cr->register_prefab(deck, deck_config);
            (void)cr->register_prefab(walker, walker_config);
            w.add(cr->connection(), ecs::type_id<NetInGame>());
            add(session, "carrier.td_input", sim::Group::Input, 0,
                [](ecs::World& world, const sim::Tick&, void* user) {
                    int& ticks = *static_cast<int*>(user);
                    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<TopDownInput>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
                    for (auto& chunk : q.chunks()) for (const auto e : chunk.entities()) {
                        ++ticks;
                        auto& in = *world.get<TopDownInput>(e);
                        const auto pos = world.get_read<scene::Transform>(e)->position;
                        in.camera_yaw = 0.0f;
                        in.camera_distance = ticks >= 20 ? 10.0f : -1.0f;
                        in.move_to.count = (ticks == 30) ? 1u : 0u;
                        in.target_point = scene::to_world(world, {pos.x, pos.y, pos.z + 1.5f});
                        in.use.count = (ticks == 60) ? 1u : 0u;
                        in.target_requested = false;
                        in.selected_target = {};
                    }
                }, &td_ticks);
        }
    };
    LocalHost host(options);
    net::SimProfile way;
    way.latency_ms = 40;
    (void)host.set_profile(0, way, way);
    for (int i = 0; i < 240; ++i) { now += kFrame; host.update(now); }
    auto& owner = host.client(0).world();
    auto& server = host.server().world();
    const auto mine = first<character::TopDown>(owner, true);
    const auto body = owned_by(server, host.client(0).client()->connection_id());
    if (!owner.alive(mine) || !server.alive(body)) { check(false, "client and server top-down ghosts live"); return; }
    const auto* srv_td = server.get_read<character::TopDown>(body);
    const auto* srv_t = server.get_read<character::UseTarget>(srv_target);
    check(owner.has<NetPredicted>(mine), "top-down ghost is predicted on owner");
    check(srv_td && std::abs(srv_td->camera_distance - 10.0f) < 0.05f, "top-down zoom replicates to server");
    check(srv_t && srv_t->uses == 1, "server counts top-down UseTarget activation once");
    check(server.get_read<scene::Transform>(body)->position.x > 10.0f &&
          server.get_read<scene::Transform>(body)->position.z > 0.8f, "character moves via click-to-move while riding carrier");
}
