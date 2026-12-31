#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "jage/ecs/hierarchy.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

// What the client's probes saw of its own ship, step by step and frame by frame.
struct Probe {
    ClientReplication* client = nullptr;
    ecs::Entity ship{}, mast{};
    std::uint64_t snaps = 0, corrections = 0, stale_after_snap = 0, snaps_seen = 0;
    bool have_end = false;
    scene::Transform step_begin{}, step_end{};
    double simulation_error = 0, presentation_error = 0;
    std::uint64_t compared_steps = 0, fading_frames = 0;
    scene::Transform drawn{};
    scene::Mat4 drawn_mast{};
    bool drew = false;
    bool write_once = false, wrote = false, write_seen = false, write_stood = false;
    bool turn_only = false;          // the write sets the rotation alone
    scene::Transform written{}, simulated_at_write{};
};
Probe g_probe;

ecs::Entity own_ship(ecs::World& w) {
    ecs::Entity e{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetOwnedLocally>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
    return e;
}

double matrix_gap(const scene::Mat4& a, const scene::Mat4& b) {
    double d = 0;
    for (int i = 0; i < 16; ++i) d = std::max(d, static_cast<double>(std::fabs(a.m[i] - b.m[i])));
    return d;
}

// Input, right after net.client.receive: a snap leaves no offset, and without a correction the step starts from the pose the last ended with.
void after_receive(ecs::World& w, const sim::Tick&, void*) {
    Probe& p = g_probe;
    if (p.client == nullptr || !w.alive(p.ship)) return;
    const ClientStats& s = p.client->stats();
    schema::Vec3 off{};
    schema::Quat rot{};
    if (s.correction_snaps != p.snaps) {
        ++p.snaps_seen;
        if (p.client->correction_offset(p.ship, off, rot)) ++p.stale_after_snap;
    }
    const scene::Transform& now = *w.get_read<scene::Transform>(p.ship);
    p.step_begin = now;
    if (p.wrote && !p.write_seen) {
        p.write_seen = true;
        const bool kept = p.turn_only ? std::memcmp(&now.rotation, &p.written.rotation, sizeof now.rotation) == 0 &&
                                            std::memcmp(&now.position, &p.simulated_at_write.position, sizeof now.position) == 0
                                      : std::memcmp(&now.position, &p.written.position, sizeof now.position) == 0 &&
                                            std::memcmp(&now.rotation, &p.simulated_at_write.rotation, sizeof now.rotation) == 0;
        p.write_stood = kept && !p.client->correction_offset(p.ship, off, rot);
    }
    if (p.have_end && s.corrections == p.corrections && !p.wrote) {
        p.simulation_error = std::max(p.simulation_error, static_cast<double>(std::fabs(now.position.x - p.step_end.position.x) + std::fabs(now.position.z - p.step_end.position.z) +
                                                                             std::fabs(now.rotation.y - p.step_end.rotation.y) + std::fabs(now.rotation.w - p.step_end.rotation.w)));
        ++p.compared_steps;
    }
    p.snaps = s.correction_snaps;
    p.corrections = s.corrections;
}

void step_end(ecs::World& w, const sim::Tick&, void*) {
    Probe& p = g_probe;
    if (p.client == nullptr || !w.alive(p.ship)) return;
    p.step_end = *w.get_read<scene::Transform>(p.ship);
    p.have_end = true;
    p.corrections = p.client->stats().corrections;
}

// Presentation at order 0, before the frame's transform system: the Transform and the LocalToWorld of the ship and its mast agree.
void present_probe(ecs::World& w, const sim::Tick&, void*) {
    Probe& p = g_probe;
    if (p.client == nullptr || !w.alive(p.ship)) return;
    const scene::Transform& t = *w.get_read<scene::Transform>(p.ship);
    const scene::LocalToWorld* m = w.get_read<scene::LocalToWorld>(p.ship);
    if (m == nullptr) return;
    double gap = matrix_gap(m->value, scene::local_matrix(t));
    if (w.alive(p.mast))
        if (const scene::LocalToWorld* mm = w.get_read<scene::LocalToWorld>(p.mast)) {
            gap = std::max(gap, matrix_gap(mm->value, m->value * scene::local_matrix(*w.get_read<scene::Transform>(p.mast))));
            p.drawn_mast = mm->value;
        }
    schema::Vec3 off{};
    schema::Quat rot{};
    if (p.client->correction_offset(p.ship, off, rot)) {
        ++p.fading_frames;
        p.presentation_error = std::max(p.presentation_error, gap);
        if (p.write_once && !p.wrote) {
            scene::Transform* tw = w.get<scene::Transform>(p.ship);
            (void)p.client->simulated_pose(p.ship, p.simulated_at_write);
            if (p.turn_only) tw->rotation = schema::Quat{0, 0.6f, 0, 0.8f};
            else tw->position.y += 0.5f;
            p.written = *tw;
            p.wrote = true;
        }
    }
    p.drawn = t;
    p.drew = true;
}

void add(Session& session, std::string_view name, sim::Group group, std::int32_t order, void (*fn)(ecs::World&, const sim::Tick&, void*)) {
    sim::System sys;
    sys.name = name;
    sys.subsystem = "net";
    sys.group = group;
    sys.order = order;
    sys.main = fn;
    (void)session.simulation().add(std::move(sys));
}

LocalHostOptions host_options(std::int64_t& now, const SeaRules& rules, float fade) {
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.client.correction_fade = fade;
    o.setup = [rules](Session& s) {
        install_sea(s, rules);
        if (s.client() == nullptr) return;
        add(s, "smoothing.after_receive", sim::Group::Input, INT_MIN + 1, &after_receive);
        add(s, "smoothing.step_end", sim::Group::LateSimulation, INT_MAX - 1, &step_end);
        add(s, "smoothing.present", sim::Group::Presentation, 0, &present_probe);
    };
    return o;
}

// Steps until the client owns its ship, then points the probes at it and hangs a mast under it on the client.
bool start(LocalHost& host, std::int64_t& now) {
    g_probe = Probe{};
    for (int i = 0; i < 600; ++i) {
        now += kFrame;
        host.update(now);
        ecs::World& cw = host.client(0).world();
        if (const ecs::Entity ship = own_ship(cw); cw.alive(ship)) {
            g_probe.client = host.client(0).client();
            g_probe.ship = ship;
            g_probe.mast = cw.create<scene::Transform>();
            cw.get<scene::Transform>(g_probe.mast)->position = {0, 5, 1};
            return ecs::set_parent(cw, g_probe.mast, ship);
        }
    }
    return false;
}

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

ecs::Entity server_ship(ecs::World& w) {
    ecs::Entity e{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0 && !e.valid()) e = v.entities()[0]; });
    return e;
}

}  // namespace

// A server push mispredicted, then a 10 m teleport while that correction fades: the snap ends the fade in the step that snapped it.
JAGE_TEST(smoothing, a_snap_while_a_correction_fades_leaves_no_offset) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 60;
    LocalHost host(host_options(now, rules, 1.0f));
    check(start(host, now), "the client owns its ship");
    schema::Vec3 off{};
    schema::Quat rot{};
    bool fading = false;
    for (int i = 0; i < 600 && !fading; ++i) {
        now += kFrame;
        host.update(now);
        fading = g_probe.client->correction_offset(g_probe.ship, off, rot);
    }
    check(fading, "a push is mispredicted and its correction fades");
    ecs::World& sw = host.server().world();
    sw.get<scene::Transform>(server_ship(sw))->position.x += 10;
    const std::uint64_t before = g_probe.client->stats().correction_snaps;
    run(host, now, 1);
    check(g_probe.client->stats().correction_snaps > before && g_probe.snaps_seen > 0, "the teleport is shown at once");
    check(g_probe.stale_after_snap == 0, "and leaves the ship without an offset in the step that snapped it");
}

// Pushes every 1.5 s: each frame's Presentation reads the drawn pose in Transform and LocalToWorld alike, the renderer after the update
// reads it too, and no step starts from it.
JAGE_TEST(smoothing, the_drawn_pose_reaches_presentation_and_the_renderer_and_never_a_step) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 45;
    LocalHost host(host_options(now, rules, 0.1f));
    check(start(host, now), "the client owns its ship");
    ecs::World& cw = host.client(0).world();
    double after_update = 0, mast_after_update = 0, farthest = 0, simulated_plus_offset = 0;
    std::uint64_t compared_frames = 0;
    for (int f = 0; f < 60 * 8; ++f) {
        g_probe.drew = false;
        now += kFrame;
        host.update(now);
        if (!g_probe.drew || !cw.alive(g_probe.ship)) continue;
        const scene::Transform shown = *cw.get_read<scene::Transform>(g_probe.ship);
        const scene::LocalToWorld* m = cw.get_read<scene::LocalToWorld>(g_probe.mast);
        after_update = std::max(after_update, static_cast<double>(std::fabs(shown.position.x - g_probe.drawn.position.x) + std::fabs(shown.position.z - g_probe.drawn.position.z)));
        if (m != nullptr) mast_after_update = std::max(mast_after_update, matrix_gap(m->value, g_probe.drawn_mast));
        farthest = std::max({farthest, static_cast<double>(std::fabs(shown.position.x)), static_cast<double>(std::fabs(shown.position.z))});
        schema::Vec3 off{};
        schema::Quat rot{};
        scene::Transform simulated{};
        if (g_probe.client->correction_offset(g_probe.ship, off, rot) && g_probe.client->simulated_pose(g_probe.ship, simulated)) {
            // between the pose the step began with and the one it left, the offset on top
            const auto part = static_cast<float>(g_probe.client->drawn_part());
            const schema::Vec3 from = g_probe.step_begin.position, to = simulated.position;
            simulated_plus_offset = std::max(simulated_plus_offset, static_cast<double>(std::fabs(from.x + (to.x - from.x) * part + off.x - shown.position.x) +
                                                                                     std::fabs(from.z + (to.z - from.z) * part + off.z - shown.position.z)));
            ++compared_frames;
        }
    }
    std::printf("    %llu fading frames, %llu steps compared: presentation %.6f, after the update %.6f and its mast %.6f at up to %.0f m, simulated plus offset %.6f, simulation %.6f\n",
                static_cast<unsigned long long>(g_probe.fading_frames), static_cast<unsigned long long>(g_probe.compared_steps), g_probe.presentation_error, after_update, mast_after_update, farthest,
                simulated_plus_offset, g_probe.simulation_error);
    check(g_probe.fading_frames > 10 && compared_frames > 0 && g_probe.compared_steps > 100, "pushes are corrected and fade over frames");
    check(g_probe.presentation_error < 1e-4, "Presentation reads the ship's and its mast's LocalToWorld composed from the drawn Transform");
    check(after_update < 1e-5, "after the update the renderer finds the pose Presentation drew");
    // the transform system composes the mast again from the drawn pose: a rounding step of the matrix Presentation moved
    check(mast_after_update < 1e-4, "and the mast's matrix composed from it");
    check(simulated_plus_offset < 1e-4, "the drawn pose lies between the step's two simulated ones, plus the offset");
    check(g_probe.simulation_error == 0, "a step starts from the pose the last step ended with, never the drawn one");
}

// The server turns the ship at rest a quarter turn at once: the drawn rotation turns back no faster than correction_turn.
JAGE_TEST(smoothing, the_drawn_rotation_turns_back_no_faster_than_the_stated_rate) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    rules.stop_at = 30;
    LocalHost host(host_options(now, rules, 0.1f));
    check(start(host, now), "the client owns its ship");
    run(host, now, 4);
    ecs::World& sw = host.server().world();
    sw.get<SeaShip>(server_ship(sw))->heading += 1.5707963f;
    double prev = -1, largest_turn = 0, largest_offset = 0;
    for (int f = 0; f < 120; ++f) {
        now += kFrame;
        host.update(now);
        schema::Vec3 off{};
        schema::Quat rot{};
        if (!g_probe.client->correction_offset(g_probe.ship, off, rot)) {
            prev = -1;
            continue;
        }
        const double angle = 2 * std::acos(std::min(1.0, std::fabs(static_cast<double>(rot.w)))) * 57.29577951308232;
        if (prev >= 0) largest_turn = std::max(largest_turn, prev - angle);
        largest_offset = std::max(largest_offset, angle);
        prev = angle;
    }
    std::printf("    offset at most %.2f degrees, turned back at most %.3f degrees a frame\n", largest_offset, largest_turn);
    check(largest_offset > 45, "the quarter turn is drawn as a rotation offset");
    check(largest_turn <= 360.0 / 60.0 + 1e-3, "which turns back at most 6 degrees a 60 Hz frame (correction_turn 360 degrees/s)");
}

// A Presentation system moves a fading ship: its write stands into the next step, which takes it as the simulated pose, and the fade ends.
JAGE_TEST(smoothing, a_presentation_write_over_a_fading_ghost_stands) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 45;
    LocalHost host(host_options(now, rules, 0.5f));
    check(start(host, now), "the client owns its ship");
    g_probe.write_once = true;
    run(host, now, 4);
    check(g_probe.wrote && g_probe.write_seen, "the probe wrote the fading ship's Transform and a step followed");
    check(g_probe.write_stood, "the next step starts from the written position and the simulated rotation, without an offset");
}

// A presentation write of the rotation alone: the written rotation stands, the position goes back to the simulated one, not the drawn
// one with its offset, and the fade ends.
JAGE_TEST(smoothing, a_presentation_write_of_the_rotation_alone_keeps_the_simulated_position) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 45;
    LocalHost host(host_options(now, rules, 0.5f));
    check(start(host, now), "the client owns its ship");
    g_probe.write_once = true;
    g_probe.turn_only = true;
    run(host, now, 4);
    check(g_probe.wrote && g_probe.write_seen, "the probe turned the fading ship and a step followed");
    check(g_probe.write_stood, "the next step starts from the written rotation and the simulated position, without an offset");
}
