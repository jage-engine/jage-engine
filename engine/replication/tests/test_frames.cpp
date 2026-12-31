#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/replication/lag.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

constexpr float kSpeed = 6;  // m/s along x, every body, unless a test sets another

std::uint64_t ghost_type(std::string_view name) { return core::fnv1a64(name) & ~(std::uint64_t{1} << 63); }

// Runners at a constant speed until `stop_at`: one per connection, predicted by its owner, and the server's others.
struct Runs {
    std::uint32_t others = 1, stop_at = 0, jump_at = 0;
    float speed = kSpeed;
    std::uint32_t send_hz = 30;
    float turn = 0;  // rad/s about y
};
struct Lane {
    Session* session = nullptr;
    Runs runs;
    std::unique_ptr<ecs::Query> own, others, connections;
    bool spawned = false;
    std::vector<std::int32_t> crewed;
};
std::vector<std::unique_ptr<Lane>> g_lanes;

NetTime net_time(ecs::World& w) {
    NetTime t{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) t = v.get_read<NetTime>()[0]; });
    return t;
}

void advance(ecs::Query& q, const Runs& runs, std::uint32_t tick, float dt, float jump) {
    const bool stopped = runs.stop_at != 0 && tick >= runs.stop_at;
    q.each_chunk([&](ecs::ChunkView& v) {
        for (scene::Transform& t : v.get<scene::Transform>()) {
            if (!stopped) t.position.x += runs.speed * dt;
            if (runs.turn != 0) {
                const float half = runs.turn * dt * static_cast<float>(tick) / 2;
                t.rotation = {0, std::sin(half), 0, std::cos(half)};
            }
            if (tick == runs.jump_at) t.position.z += jump;
        }
    });
}

// Both sides, in the Predicted group: the owner's body.
void run_own(ecs::World& w, const sim::Tick& tick, void* user) {
    auto& l = *static_cast<Lane*>(user);
    advance(*l.own, l.runs, net_time(w).server_tick.value, static_cast<float>(tick.dt), 50);
}

void serve(ecs::World& w, const sim::Tick& tick, void* user) {
    auto& l = *static_cast<Lane*>(user);
    ServerReplication& server = *l.session->server();
    if (!l.spawned) {
        l.spawned = true;
        for (std::uint32_t i = 0; i < l.runs.others; ++i) w.get<scene::Transform>(server.spawn(ghost_type("frames.other")))->position.y = static_cast<float>(i + 1);
    }
    std::vector<std::int32_t> fresh;
    l.connections->each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (const std::int32_t id = v.get_read<NetConnectionId>()[i].value; w.has<NetInGame>(v.entities()[i]) && std::find(l.crewed.begin(), l.crewed.end(), id) == l.crewed.end()) fresh.push_back(id);
    });
    for (const std::int32_t id : fresh) {
        (void)server.spawn(ghost_type("frames.own"), id);
        l.crewed.push_back(id);
    }
    advance(*l.others, l.runs, server.tick().value, static_cast<float>(tick.dt), 50);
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

void install(Session& session, const Runs& runs) {
    ecs::World& w = session.world();
    const ecs::Entity own = w.create<scene::Transform, scene::LocalToWorld, NetOwner>(), other = w.create<scene::Transform, scene::LocalToWorld, NetHitShape>();
    const GhostConfig own_config{.name = "frames.own", .mode = NetGhostMode::OwnerPredicted}, other_config{.name = "frames.other", .mode = NetGhostMode::Interpolated};
    auto l = std::make_unique<Lane>();
    l->session = &session;
    l->runs = runs;
    const ecs::TypeId pose = ecs::type_id<scene::Transform>(), prefab = ecs::type_id<NetGhostPrefab>();
    l->own = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{pose, ecs::type_id<NetOwner>(), ecs::type_id<Simulated>()}, {prefab}, {}, {}, false});
    l->others = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{pose, ecs::type_id<NetHitShape>(), ecs::type_id<NetGhost>()}, {prefab}, {}, {}, false});
    l->connections = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetConnection>(), ecs::type_id<NetConnectionId>()}, {}, {}, {}, false});
    add(session, "frames.own", sim::Group::Predicted, 0, &run_own, l.get());
    if (ServerReplication* s = session.server()) {
        (void)s->register_prefab(own, own_config);
        (void)s->register_prefab(other, other_config);
        add(session, "frames.serve", sim::Group::Simulation, 0, &serve, l.get());
    } else if (ClientReplication* c = session.client()) {
        (void)c->register_prefab(own, own_config);
        (void)c->register_prefab(other, other_config);
        w.add(c->connection(), ecs::type_id<NetInGame>());
    }
    g_lanes.push_back(std::move(l));
}

// A 30 Hz server and one client 60 ms away, both updated once a frame.
struct Rig {
    std::int64_t now = 0;
    double fps = 90, frames = 0;
    LocalHost host;
    ecs::Entity own{}, other{};

    static LocalHostOptions options(std::int64_t& now, const Runs& runs, bool between) {
        g_lanes.clear();
        LocalHostOptions o;
        o.clients = 1;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.lag_ticks = 64;
        o.server.send_hz = runs.send_hz;
        o.client.draw_between_steps = between;
        o.setup = [runs](Session& s) { install(s, runs); };
        return o;
    }
    Rig(double rate, const Runs& runs, bool between = true) : fps(rate), host(options(now, runs, between)) {
        net::SimProfile way;
        way.latency_ms = 30;
        (void)host.set_profile(0, way, way);
    }
    ecs::World& world() { return host.client(0).world(); }
    ClientReplication& repl() { return *host.client(0).client(); }
    void frame() {
        frames += 1;
        now = static_cast<std::int64_t>(frames * 1e9 / fps);
        host.update(now);
    }
    void run(double seconds) {
        for (double n = std::round(seconds * fps); n > 0; n -= 1) frame();
        own = find(ecs::type_id<NetOwner>());
        other = find(ecs::type_id<NetHitShape>());
        check(world().alive(own) && world().alive(other), "the client has its own body and the server's");
    }
    ecs::Entity find(ecs::TypeId kind) {
        ecs::Entity e{};
        ecs::Query q(world(), ecs::QueryDesc{{kind, ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
        return e;
    }
    scene::Transform pose(ecs::Entity e) {
        const scene::Transform* t = world().get_read<scene::Transform>(e);
        return t != nullptr ? *t : scene::Transform{};
    }
};

// The largest deviation of a frame's way from the constant speed's, as a part of it.
struct Evenness {
    double last = std::numeric_limits<double>::quiet_NaN(), worst = 0;
    void note(double x, double way) {
        if (!std::isnan(last)) worst = std::max(worst, std::fabs((x - last) / way - 1));
        last = x;
    }
};

struct Steps {
    std::vector<std::uint64_t> hashes;
};
struct StepPoses {
    ecs::Entity own{}, other{};
    scene::Transform own_pose{}, other_pose{};
};
void note_poses(ecs::World& w, const sim::Tick&, void* user) {
    auto& p = *static_cast<StepPoses*>(user);
    p.own_pose = *w.get_read<scene::Transform>(p.own);
    p.other_pose = *w.get_read<scene::Transform>(p.other);
}
// What the client's steps place beside the two bodies, on an arm that turns with the body, and what they find of it.
constexpr schema::Vec3 kArm{0.5f, 1.5f, -0.5f};
struct Placed {
    ecs::Entity ghost[3]{}, entity[3]{};  // beside the own body between its own steps, beside the own body by its name, beside the remote one by its name
    scene::Transform left[3]{};
    std::uint32_t steps = 0, lost = 0;
};
schema::Vec3 on_arm(const scene::Transform& body, const schema::Vec3& arm) {
    const schema::Quat& q = body.rotation;
    const schema::Vec3 u{q.x, q.y, q.z}, c{u.y * arm.z - u.z * arm.y + q.w * arm.x, u.z * arm.x - u.x * arm.z + q.w * arm.y, u.x * arm.y - u.y * arm.x + q.w * arm.z};
    return {body.position.x + arm.x + 2 * (u.y * c.z - u.z * c.y), body.position.y + arm.y + 2 * (u.z * c.x - u.x * c.z), body.position.z + arm.z + 2 * (u.x * c.y - u.y * c.x)};
}
double apart(const schema::Vec3& a, const schema::Vec3& b) {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y), static_cast<double>(a.z - b.z));
}
void place_beside(ecs::World& w, const sim::Tick&, void* user) {
    auto& p = *static_cast<Placed*>(user);
    for (int i = 0; i < 3; ++i) {
        scene::Transform t = *w.get_read<scene::Transform>(p.entity[i]);
        if (p.steps != 0 && std::memcmp(&t, &p.left[i], sizeof t) != 0) ++p.lost;
        const scene::Transform body = *w.get_read<scene::Transform>(p.ghost[i]);
        t.position = on_arm(body, kArm);
        t.rotation = body.rotation;
        *w.get<scene::Transform>(p.entity[i]) = p.left[i] = t;
    }
    ++p.steps;
}
void note_hash(ecs::World& w, const sim::Tick&, void* user) { static_cast<Steps*>(user)->hashes.push_back(ecs::world_hash(w)); }

}  // namespace

// A 30 Hz session drawn at 90 and 144 frames a second, every body at 6 m/s: each frame moves the own body, the remote one and a
// child by the same way. Without drawing between steps a frame moves them by a whole step or not at all.
JAGE_TEST(frames, a_body_at_constant_speed_moves_the_same_way_every_frame) {
    for (const bool between : {false, true})
        for (const double fps : {90.0, 144.0}) {
            Rig r(fps, Runs{}, between);
            r.run(8);
            ecs::World& w = r.world();
            const ecs::Entity mast = w.create<scene::Transform, scene::LocalToWorld>();
            w.get<scene::Transform>(mast)->position = {0, 2, 0};
            check(ecs::set_parent(w, mast, r.own), "a child under the own body");
            r.frame();
            Evenness own, other, child;
            double behind = 0;
            for (int f = 0; f < static_cast<int>(fps) * 4; ++f) {
                r.frame();
                const double way = static_cast<double>(kSpeed) / fps;
                own.note(static_cast<double>(r.pose(r.own).position.x), way);
                other.note(static_cast<double>(r.pose(r.other).position.x), way);
                child.note(static_cast<double>(w.get_read<scene::LocalToWorld>(mast)->value.m[12]), way);
                scene::Transform simulated = r.pose(r.own);
                (void)r.repl().simulated_pose(r.own, simulated);
                behind = std::max(behind, static_cast<double>(simulated.position.x - r.pose(r.own).position.x));
            }
            std::printf("    %.0f frames a second, drawn %s steps: the way of a frame differs by at most %.3f %% (own), %.3f %% (remote), %.3f %% (child); the own body at most %.4f m behind its step\n",
                        fps, between ? "between" : "at", own.worst * 100, other.worst * 100, child.worst * 100, behind);
            if (between) {
                check(own.worst < 0.01 && other.worst < 0.01 && child.worst < 0.01, "every frame moves every body by the same way, within one percent");
                check(behind <= static_cast<double>(kSpeed) / 30 * 1.001, "the own body is drawn at most a step's way behind");
            } else {
                check(own.worst > 0.9 && other.worst > 0.9, "a frame at the steps' poses stands or jumps");
            }
        }
}

// Two bodies at 6 m/s that turn, and what the client's steps place beside them on an arm: with DrawnBetweenSteps it stays on the arm of the drawn
// body in every frame, a lamp on it is extracted there, the next step finds its own pose, and every step is the same drawn and not.
JAGE_TEST(frames, what_a_step_places_beside_a_ghost_is_drawn_beside_it) {
    renderer::link_renderer_components();
    Steps steps[2];
    for (const bool between : {false, true}) {
        Runs runs;
        runs.turn = 1;
        Rig r(90, runs, between);
        r.run(8);
        ecs::World& w = r.world();
        Placed placed;
        ecs::Entity lamps[3]{};
        for (int i = 0; i < 3; ++i) {
            placed.ghost[i] = i < 2 ? r.own : r.other;
            placed.entity[i] = w.create<scene::Transform, scene::LocalToWorld, DrawnBetweenSteps>();
            if (i > 0) w.get<DrawnBetweenSteps>(placed.entity[i])->ghost.id = placed.ghost[i].id();
            lamps[i] = w.create<scene::Transform, scene::LocalToWorld, renderer::Light>();
            w.get<scene::Transform>(lamps[i])->position = {0, 0, -1};
            check(ecs::set_parent(w, lamps[i], placed.entity[i]), "a lamp on the placed entity");
        }
        add(r.host.client(0), "frames.beside", sim::Group::Simulation, 0, &place_beside, &placed);
        add(r.host.client(0), "frames.hash", sim::Group::LateSimulation, INT_MAX - 1, &note_hash, &steps[between ? 1 : 0]);
        for (int f = 0; f < 6; ++f) r.frame();
        renderer::Extractor extractor;
        std::vector<renderer::ExtractedInstance> instances;
        std::vector<renderer::ExtractedLight> lights;
        renderer::ExtractedCamera camera;
        double off[3]{}, lamp_off = 0;
        std::uint32_t lit = 0, at_step = 0;
        for (int f = 0; f < 90 * 4; ++f) {
            r.frame();
            (void)extractor.extract(w, instances, lights, camera, false);
            for (int i = 0; i < 3; ++i) {
                const scene::Transform body = r.pose(placed.ghost[i]), drawn = r.pose(placed.entity[i]);
                off[i] = std::max(off[i], apart(drawn.position, on_arm(body, kArm)));
                for (const renderer::ExtractedLight& l : lights)
                    if (l.entity == lamps[i].id()) {
                        lamp_off = std::max(lamp_off, apart(l.position, on_arm(drawn, {0, 0, -1})));
                        ++lit;
                    }
                scene::Transform simulated = drawn;
                (void)r.repl().simulated_pose(placed.entity[i], simulated);
                if (std::memcmp(&simulated, &placed.left[i], sizeof simulated) == 0) ++at_step;
            }
        }
        const double way = static_cast<double>(kSpeed) / 90;
        std::printf("    drawn %s steps: off the drawn body's arm by at most %.6f m (its own steps), %.6f m (the own body named), %.6f m (the remote one named) of %.4f m a frame; its lamp %.6f m; %u steps\n",
                    between ? "between" : "at", off[0], off[1], off[2], way, lamp_off, placed.steps);
        check(off[0] < way * 0.01 && off[1] < way * 0.01 && off[2] < way * 0.01, "every frame draws the placed entity on the arm of the drawn body, within one percent of the frame's way");
        check(lit == 3 * 360 && lamp_off < way * 0.01, "its lamp is extracted where it is drawn");
        check(at_step == 3 * 360, "the simulated pose is the one the step placed, bit for bit");
        check(placed.steps > 100 && placed.lost == 0, "every step finds the pose the step before it placed, bit for bit");
    }
    check(steps[0].hashes.size() > 100 && steps[0].hashes == steps[1].hashes, "the client's world is the same at every step, drawn between them or not");
}

// Bug: a step's way past 10 m counted as a jump whatever the body's speed, so a ship at 300 m/s jerked at 30 Hz. At 600 m/s a step is 20 m, a
// pair of states sent every second tick 40 m.
JAGE_TEST(frames, a_ship_at_600_metres_a_second_moves_the_same_way_every_frame) {
    for (const std::uint32_t send_hz : {30u, 15u})
        for (const double fps : {90.0, 144.0}) {
            Runs runs;
            runs.speed = 600;
            runs.send_hz = send_hz;
            Rig r(fps, runs);
            r.run(8);
            r.frame();
            Evenness own, other;
            for (int f = 0; f < static_cast<int>(fps) * 4; ++f) {
                r.frame();
                own.note(static_cast<double>(r.pose(r.own).position.x), 600 / fps);
                other.note(static_cast<double>(r.pose(r.other).position.x), 600 / fps);
            }
            std::printf("    600 m/s, %.0f frames and %u snapshots a second: the way of a frame differs by at most %.3f %% (own), %.3f %% (remote)\n", fps, send_hz, own.worst * 100,
                        other.worst * 100);
            check(own.worst < 0.01 && other.worst < 0.01, "every frame moves both ships by the same way, within one percent");
        }
}

// The sea with pushes and lost packets at 90 frames a second, with and without drawing between steps: every step of both worlds, the
// corrections and the ticks replayed are the same.
JAGE_TEST(frames, drawing_between_steps_changes_no_step) {
    // the server's NetProtocolVersion hashes the process's inputs: both runs start with the helm among them
    check(register_input(ecs::type_id<SeaHelm>()), "the helm registers as an input");
    Steps server[2], client[2];
    ClientStats stats[2];
    for (int k = 0; k < 2; ++k) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.profile = "d21";
        o.clock = [&now] { return now; };
        o.client.draw_between_steps = k == 1;
        o.setup = [&](Session& s) {
            SeaRules rules;
            rules.npcs = 8;
            rules.push_every = 60;
            install_sea(s, rules);
            add(s, "frames.hash", sim::Group::LateSimulation, INT_MAX - 1, &note_hash, s.server() != nullptr ? &server[k] : &client[k]);
        };
        LocalHost host(o);
        for (int f = 1; f <= 90 * 20; ++f) host.update(now = static_cast<std::int64_t>(static_cast<double>(f) * 1e9 / 90));
        stats[k] = host.client(0).client()->stats();
    }
    std::printf("    %zu client steps and %zu server steps, %llu corrections, %llu ticks replayed, %llu ghosts drawn in the last frame\n", client[1].hashes.size(), server[1].hashes.size(),
                static_cast<unsigned long long>(stats[1].corrections), static_cast<unsigned long long>(stats[1].resimulated_ticks), static_cast<unsigned long long>(stats[1].drawn_ghosts));
    check(stats[1].drawn_ghosts > 4 && stats[0].drawn_ghosts == 0, "one run draws between steps, the other does not");
    check(stats[1].corrections > 5, "the pushes correct the client");
    check(client[0].hashes.size() > 500 && client[0].hashes == client[1].hashes, "the client's world is the same at every step");
    check(server[0].hashes.size() > 500 && server[0].hashes == server[1].hashes, "the server's world is the same at every step");
    check(stats[0].corrections == stats[1].corrections && stats[0].resimulated_ticks == stats[1].resimulated_ticks, "the same corrections and replayed ticks");
}

// Off, every frame leaves the ghosts where the last step put them, to the bit. Switched every seven frames, so in every phase of a step, no
// frame takes a body further than a step beyond the frame's own way.
JAGE_TEST(frames, the_drawing_between_steps_switches_while_ghosts_move) {
    StepPoses step;
    Rig r(90, Runs{}, false);
    r.run(8);
    step.own = r.own;
    step.other = r.other;
    add(r.host.client(0), "frames.poses", sim::Group::LateSimulation, INT_MAX - 1, &note_poses, &step);
    for (int f = 0; f < 6; ++f) r.frame();
    scene::Transform own = r.pose(r.own), other = r.pose(r.other);
    std::uint32_t off_step = 0, drawn = 0;
    double longest = 0;
    bool on = false;
    for (int f = 0; f < 90 * 8; ++f) {
        if (f >= 180 && f % 7 == 0) r.repl().set_draw_between_steps(on = !on);
        r.frame();
        const scene::Transform a = r.pose(r.own), b = r.pose(r.other);
        const bool at_step = std::memcmp(&a, &step.own_pose, sizeof a) == 0 && std::memcmp(&b, &step.other_pose, sizeof b) == 0;
        if (!at_step) ++(on ? drawn : off_step);
        longest = std::max({longest, std::fabs(static_cast<double>(a.position.x - own.position.x)), std::fabs(static_cast<double>(b.position.x - other.position.x))});
        own = a;
        other = b;
    }
    const double most = static_cast<double>(kSpeed) / 30 + static_cast<double>(kSpeed) / 90;
    std::printf("    %u frames off a step's pose while it is off, %u while it is on, the longest way of a frame %.4f m of %.4f m\n", off_step, drawn, longest, most);
    check(off_step == 0, "switched off, a frame shows the last step's poses, bit for bit");
    check(drawn > 150, "switched on, the frames draw between the steps");
    check(longest <= most * 1.01, "a switch moves no body further than a step beyond the frame's way");
}

// NetTime's pair is the view the frame drew: the server's rewind to it stands where the client drew the target, in every frame.
JAGE_TEST(frames, a_shot_rewinds_to_where_the_frame_drew_its_target) {
    Rig r(90, Runs{});
    r.run(6);
    double worst = 0;
    int shots = 0;
    for (int f = 0; f < 360; ++f) {
        r.frame();
        const NetTime t = net_time(r.world());
        for (const HitCandidate& c : r.host.server().server()->lag().gather(t.interpolation_tick, t.interpolation_fraction, schema::Vec3{}, std::numeric_limits<float>::max()))
            if (std::fabs(c.position.y - 1) < 0.01f) {
                worst = std::max(worst, std::fabs(static_cast<double>(c.position.x - r.pose(r.other).position.x)));
                ++shots;
            }
    }
    std::printf("    %d shots: the rewound body stands at most %.5f m from where the frame drew it, a step moves it 0.2 m\n", shots, worst);
    check(shots > 300 && worst < 0.001, "every frame's view rewinds to its drawn pose");
}

// Bodies that stopped, then a paused client while bodies run: the picture stands to the last bit.
JAGE_TEST(frames, a_stopped_body_and_a_paused_client_draw_a_still_picture) {
    Rig r(144, Runs{1, 240, 0});
    r.run(12);
    const scene::Transform own = r.pose(r.own), other = r.pose(r.other);
    std::uint32_t moved = 0;
    for (int f = 0; f < 144; ++f) {
        r.frame();
        const scene::Transform a = r.pose(r.own), b = r.pose(r.other);
        if (std::memcmp(&a, &own, sizeof a) != 0 || std::memcmp(&b, &other, sizeof b) != 0) ++moved;
    }
    check(moved == 0, "a body that stopped is drawn at one pose");
    Rig p(144, Runs{});
    p.run(8);
    p.host.client(0).simulation().pause(true);
    p.frame();
    const scene::Transform held = p.pose(p.own), seen = p.pose(p.other);
    for (int f = 0; f < 144; ++f) {
        p.frame();
        const scene::Transform a = p.pose(p.own), b = p.pose(p.other);
        if (std::memcmp(&a, &held, sizeof a) != 0 || std::memcmp(&b, &seen, sizeof b) != 0) ++moved;
    }
    check(moved == 0, "a paused client draws the frame it stopped in");
}

// A jump of 50 m to the side at tick 240, of a runner and of a ship at 600 m/s: no frame draws a body between the two places.
JAGE_TEST(frames, a_teleport_is_not_drawn_between) {
    for (const float speed : {kSpeed, 600.0f}) {
        Rig r(144, Runs{1, 0, 240, speed});
        r.run(6);
        std::uint32_t between = 0;
        for (int f = 0; f < 144 * 5; ++f) {
            r.frame();
            for (const ecs::Entity e : {r.own, r.other})
                if (const float z = r.pose(e).position.z; z > 0.01f && z < 49.99f) ++between;
        }
        std::printf("    %.0f m/s: %u frames drew a body on the way\n", static_cast<double>(speed), between);
        check(r.pose(r.own).position.z > 49.99f && r.pose(r.other).position.z > 49.99f, "both bodies jumped");
        check(between == 0, "no frame draws a body on the way");
    }
}

// 200 remote bodies in motion: what a frame's drawing and its restore cost, without an allocation once its storage stands.
JAGE_TEST(frames, drawing_two_hundred_ghosts_allocates_nothing) {
    Rig r(90, Runs{200, 0, 0});
    r.run(8);
    ClientReplication& c = r.repl();
    const std::uint64_t ns = c.stats().draw_ns;
    constexpr int kFrames = 200;
    jage::test_alloc::start();
    for (int f = 0; f < kFrames; ++f) c.present_begin(1e-4);
    const jage::test_alloc::Allocations a = jage::test_alloc::stop();
    std::printf("    %llu ghosts drawn, %.1f us a frame with the restore, %llu allocations in %d frames\n", static_cast<unsigned long long>(c.stats().drawn_ghosts),
                static_cast<double>(c.stats().draw_ns - ns) / kFrames / 1000, static_cast<unsigned long long>(a.thread_count), kFrames);
    check(c.stats().drawn_ghosts >= 200, "every ghost is drawn between its steps");
    check(!jage::test_alloc::counts() || a.thread_count == 0, "drawing allocates nothing");
}
