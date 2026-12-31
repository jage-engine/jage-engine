#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/token.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/authority.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/interest.hpp"
#include "jage/replication/lag.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

using namespace jage::replication;
namespace ecs = jage::ecs;
namespace geo = jage::geo;
namespace sc = jage::scene;
namespace schema = jage::schema;
namespace sim = jage::sim;
using jage::test::check;

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

struct LwHelm {
    float vx = 0;
    float vz = 0;
    float yaw_rate = 0;
};
struct LwShip {
    float heading = 0;
};
struct LwTargetEvent {
    schema::Vec3d target{};
    std::uint32_t seq = 0;
};

}  // namespace

JAGE_SCHEMA_TRAITS_NAMED(LwHelm, "LwHelm");
JAGE_SCHEMA_TRAITS_NAMED(LwShip, "LwShip");
JAGE_SCHEMA_TRAITS_NAMED(LwTargetEvent, "LwTargetEvent");

JAGE_COMPONENT_IMPL(LwHelm, 1) {
    JAGE_FIELD(vx);
    JAGE_FIELD(vz);
    JAGE_FIELD(yaw_rate);
}
JAGE_COMPONENT_IMPL(LwShip, 1) {
    JAGE_FIELD(heading).replicated().interpolated().quantize_step(0.0001);
}
JAGE_EVENT_IMPL(LwTargetEvent, 1) {
    b.route(jage::schema::EventRoute::ClientToServer);
    JAGE_FIELD(target).replicated();
    JAGE_FIELD(seq).replicated();
}

namespace {

schema::Quatd yaw_quatd(double h) noexcept {
    return {0.0, jage::core::detmath::sin(h * 0.5), 0.0, jage::core::detmath::cos(h * 0.5)};
}

double vec3d_dist(const schema::Vec3d& a, const schema::Vec3d& b) noexcept {
    const double dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

struct DiagCapture {
    struct Entry {
        jage::core::Severity severity = jage::core::Severity::Info;
        std::string subsystem;
        std::string message;
    };
    std::vector<Entry> entries;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;

    DiagCapture() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink(&on_diag, this);
    }
    ~DiagCapture() { jage::core::set_diagnostic_sink(prev, prev_user); }

    static void on_diag(const jage::core::Diagnostic& d, void* u) {
        auto& self = *static_cast<DiagCapture*>(u);
        self.entries.push_back({d.severity, std::string(d.subsystem), std::string(d.message)});
        if (self.prev != nullptr) self.prev(d, self.prev_user);
    }
    [[nodiscard]] std::size_t count(jage::core::Severity severity, std::string_view needle) const {
        std::size_t n = 0;
        for (const Entry& e : entries)
            if (e.severity == severity && e.message.find(needle) != std::string::npos) ++n;
        return n;
    }
    [[nodiscard]] std::size_t count_errors(std::string_view needle) const { return count(jage::core::Severity::Error, needle); }
};

struct LwState {
    std::unique_ptr<ecs::Query> ships;
    std::unique_ptr<ecs::Query> helms;
    std::unique_ptr<geo::FloatingOrigin> origin;
    float vx = 8.4f;
    float vz = 8.4f;
    float yaw_rate = 0.05f;
    bool steer_active = true;
};

void lw_sail(ecs::World&, const sim::Tick& tick, void* user) {
    auto& st = *static_cast<LwState*>(user);
    const double dt = tick.dt;
    st.ships->each_chunk([&](ecs::ChunkView& v) {
        const auto ship = v.get<LwShip>();
        const auto helm = v.get_read<LwHelm>();
        const auto wp = v.get<sc::WorldPosition>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            ship[i].heading += helm[i].yaw_rate * static_cast<float>(dt);
            wp[i].ecef.x += static_cast<double>(helm[i].vx) * dt;
            wp[i].ecef.z += static_cast<double>(helm[i].vz) * dt;
            wp[i].rotation = yaw_quatd(static_cast<double>(ship[i].heading));
        }
    });
}

void lw_steer(ecs::World&, const sim::Tick&, void* user) {
    auto& st = *static_cast<LwState*>(user);
    st.helms->each_chunk([&](ecs::ChunkView& v) {
        const auto helm = v.get<LwHelm>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            helm[i].vx = st.steer_active ? st.vx : 0.0f;
            helm[i].vz = st.steer_active ? st.vz : 0.0f;
            helm[i].yaw_rate = st.steer_active ? st.yaw_rate : 0.0f;
        }
    });
}

constexpr std::string_view kLwShipPrefab = "lw.ship";
std::uint64_t lw_ship_hash() { return jage::core::fnv1a64(kLwShipPrefab) & ~(std::uint64_t{1} << 63); }

std::shared_ptr<LwState> install_lw(Session& s, bool attach_origin, const schema::Vec3d& start_origin, double shift_distance, float vx = 8.4f, float vz = 8.4f, float yaw_rate = 0.05f) {
    ecs::World& w = s.world();
    (void)register_input(ecs::type_id<LwHelm>());
    auto st = std::make_shared<LwState>();
    st->vx = vx;
    st->vz = vz;
    st->yaw_rate = yaw_rate;
    st->ships = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<LwShip>(), ecs::type_id<LwHelm>(), ecs::type_id<sc::WorldPosition>(), ecs::type_id<Simulated>()}, {}, {}, {}, false});
    st->helms = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<LwHelm>(), ecs::type_id<NetOwnedLocally>()}, {}, {}, {}, false});
    const ecs::Entity prefab = w.create<sc::WorldPosition, sc::Transform, LwShip, LwHelm, NetAutoCommandTarget, NetOwner, NetHitShape, NetInterpolationDelay>();
    w.get<NetHitShape>(prefab)->radius = 0.25f;
    GhostConfig cfg;
    cfg.name = std::string(kLwShipPrefab);
    cfg.mode = NetGhostMode::OwnerPredicted;
    if (ServerReplication* srv = s.server()) {
        (void)srv->register_prefab(prefab, cfg);
    } else if (ClientReplication* cli = s.client()) {
        (void)cli->register_prefab(prefab, cfg);
        if (w.alive(cli->connection())) w.add(cli->connection(), ecs::type_id<NetInGame>());
    }
    sim::System sail;
    sail.name = "lw.sail";
    sail.subsystem = "lw";
    sail.group = schema::SystemGroup::Predicted;
    sail.main = &lw_sail;
    sail.user = st.get();
    (void)s.simulation().add(std::move(sail));
    if (s.client() != nullptr) {
        sim::System steer;
        steer.name = "lw.steer";
        steer.subsystem = "lw";
        steer.group = schema::SystemGroup::Input;
        steer.main = &lw_steer;
        steer.user = st.get();
        (void)s.simulation().add(std::move(steer));
    }
    if (attach_origin) {
        st->origin = geo::FloatingOrigin::flat(s.simulation(), start_origin, shift_distance);
    }
    s.attach(st);
    return st;
}

ecs::Entity find_ghost_by_id(ecs::World& w, std::int32_t ghost_id) {
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, true});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto g = v.get_read<NetGhost>();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (g[i].id == ghost_id) found = v.entities()[i];
    });
    return found;
}

// Two ships 10 m apart, and in every frame two shots from one that graze the other's 3 m sphere with 15 mm left.
void graze_at_700km(const char* profile, bool loses) {
    std::int64_t now = 0;
    const schema::Vec3d start_origin{700'000.0, 0.0, 400'000.0};
    std::unique_ptr<geo::FloatingOrigin> cli_origin;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = profile;
    o.clock = [&] { return now; };
    o.server.lag_ticks = 64;
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) {
        if (ServerReplication* sr = s.server()) {
            const ecs::Entity prefab = s.world().create<sc::WorldPosition, sc::Transform, NetHitShape>();
            s.world().get<NetHitShape>(prefab)->radius = 3.0f;
            GhostConfig g;
            g.name = "ship.700km";
            g.mode = NetGhostMode::Interpolated;
            (void)sr->register_prefab(prefab, g);
        } else if (ClientReplication* cr = s.client()) {
            s.world().add(cr->connection(), ecs::type_id<NetInGame>());
            const ecs::Entity prefab = s.world().create<sc::WorldPosition, sc::Transform, NetHitShape>();
            s.world().get<NetHitShape>(prefab)->radius = 3.0f;
            GhostConfig g;
            g.name = "ship.700km";
            g.mode = NetGhostMode::Interpolated;
            (void)cr->register_prefab(prefab, g);
            cli_origin = geo::FloatingOrigin::flat(s.simulation(), start_origin, 1000.0);
        }
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const std::uint64_t stype = jage::core::fnv1a64("ship.700km") & ~(std::uint64_t{1} << 63);
    const ecs::Entity ship_a = server.spawn(stype, 0);
    const ecs::Entity ship_b = server.spawn(stype, 0);
    const double dt = 1.0 / 30.0;
    double ax = 700000.0, az = 400000.0;
    double bx = 700000.025, bz = 400010.0;
    sw.get<sc::WorldPosition>(ship_a)->ecef = {ax, 0.0, az};
    sw.get<sc::WorldPosition>(ship_b)->ecef = {bx, 0.0, bz};
    const double vax = 5.0, vaz = 0.0;
    const double vbx = 4.3, vbz = 0.7;
    struct ExactPos { bool valid = false; double ax = 0, az = 0, bx = 0, bz = 0; };
    std::vector<ExactPos> history(2000);
    double max_srv_sep_err_mm = 0.0, max_cli_sep_err_mm = 0.0;
    double max_hit_err_mm = 0.0, max_cli_vs_srv_hit_mm = 0.0, max_same_ray_hit_mm = 0.0, max_off_sphere_mm = 0.0;
    int shots = 0, same_ray_hits = 0, srv_misses_from_exact = 0, cli_vs_srv_misses = 0, hit_gt_5mm = 0;
    int samples = 0;
    bool focus_set = false;
    std::uint32_t last_srv_tick = server.tick().value;
    for (int f = 0; f < 420; ++f) {
        now += kFrame;
        const std::uint32_t cur_tick = server.tick().value;
        if (cur_tick != last_srv_tick) {
            last_srv_tick = cur_tick;
            ax += vax * dt;
            az += vaz * dt;
            bx += vbx * dt;
            bz += vbz * dt;
            sw.get<sc::WorldPosition>(ship_a)->ecef = {ax, 0.0, az};
            sw.get<sc::WorldPosition>(ship_b)->ecef = {bx, 0.0, bz};
        }
        host.update(now);
        const NetTick srv_tick = server.lag().newest();
        if (srv_tick.value < history.size() && !history[srv_tick.value].valid) history[srv_tick.value] = {true, ax, az, bx, bz};
        const sc::WorldPosition* sa = sw.get_read<sc::WorldPosition>(ship_a);
        const sc::WorldPosition* sb = sw.get_read<sc::WorldPosition>(ship_b);
        const double d_exact = std::hypot(bx - ax, bz - az);
        const double d_srv = std::hypot(sb->ecef.x - sa->ecef.x, sb->ecef.z - sa->ecef.z);
        max_srv_sep_err_mm = std::max(max_srv_sep_err_mm, std::fabs(d_srv - d_exact) * 1000.0);
        const std::int32_t gid_a = server.ghost_info(ship_a).id;
        const std::int32_t gid_b = server.ghost_info(ship_b).id;
        const ecs::Entity ca = gid_a > 0 ? client.ghost_entity(gid_a) : ecs::Entity{};
        const ecs::Entity cb = gid_b > 0 ? client.ghost_entity(gid_b) : ecs::Entity{};
        if (!focus_set && ca.valid() && cli_origin) {
            cli_origin->set_focus(ca);
            focus_set = true;
        }
        const NetTime* nt = nullptr;
        ecs::Query time_q(cw, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
        time_q.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) nt = &v.get_read<NetTime>()[0]; });
        if (f >= 180 && nt != nullptr && nt->interpolation_tick.valid() && ca.valid() && cb.valid()) {
            const sc::Transform* ta = cw.get_read<sc::Transform>(ca);
            const sc::Transform* tb = cw.get_read<sc::Transform>(cb);
            const sc::SceneOrigin* orig = sc::find_scene_origin(cw);
            const std::uint32_t t1 = nt->interpolation_tick.value;
            const std::uint32_t t0 = t1 > 0 ? t1 - 1 : 0;
            const double frac = static_cast<double>(nt->interpolation_fraction);
            if (orig != nullptr && t1 < history.size() && history[t0].valid && history[t1].valid) {
                const double eax = history[t0].ax + (history[t1].ax - history[t0].ax) * frac;
                const double eaz = history[t0].az + (history[t1].az - history[t0].az) * frac;
                const double ebx = history[t0].bx + (history[t1].bx - history[t0].bx) * frac;
                const double ebz = history[t0].bz + (history[t1].bz - history[t0].bz) * frac;
                const double d_ex_view = std::hypot(ebx - eax, ebz - eaz);
                const double d_cli = std::hypot(static_cast<double>(tb->position.x) - static_cast<double>(ta->position.x),
                                                static_cast<double>(tb->position.z) - static_cast<double>(ta->position.z));
                max_cli_sep_err_mm = std::max(max_cli_sep_err_mm, std::fabs(d_cli - d_ex_view) * 1000.0);
                ++samples;
                if (f >= 200 && f < 360) {
                    const double edx = ebx - eax, edz = ebz - eaz;
                    const double edist = std::hypot(edx, edz);
                    const double px = -edz / edist, pz = edx / edist;
                    for (const double sign : {1.0, -1.0}) {
                        const double sin_t = (2.985 / edist) * sign;
                        const double cos_t = std::sqrt(1.0 - sin_t * sin_t);
                        const double ux = edx / edist, uz = edz / edist;
                        const double dir_x = ux * cos_t + px * sin_t;
                        const double dir_z = uz * cos_t + pz * sin_t;
                        const double eb_proj = edx * dir_x + edz * dir_z;
                        const double ec_val = edx * edx + edz * edz - 9.0;
                        const double ex_t = eb_proj - std::sqrt(std::max(0.0, eb_proj * eb_proj - ec_val));
                        const double ex_hx = eax + dir_x * ex_t, ex_hz = eaz + dir_z * ex_t;
                        RewindHitWorld hit;
                        const bool srv_hit = server.lag().raycast_world(nt->interpolation_tick, nt->interpolation_fraction,
                                                                        schema::Vec3d{eax, 0.0, eaz},
                                                                        schema::Vec3d{dir_x, 0.0, dir_z},
                                                                        50.0, hit, ship_a);
                        const double cax = orig->ecef.x + static_cast<double>(ta->position.x);
                        const double caz = orig->ecef.z + static_cast<double>(ta->position.z);
                        const double cbx = orig->ecef.x + static_cast<double>(tb->position.x);
                        const double cbz = orig->ecef.z + static_cast<double>(tb->position.z);
                        const double cdx = cbx - cax, cdz = cbz - caz;
                        const double cb_proj = cdx * dir_x + cdz * dir_z;
                        const double cc_val = cdx * cdx + cdz * cdz - 9.0;
                        const bool cli_hit = (cb_proj * cb_proj - cc_val) >= 0.0;
                        ++shots;
                        if (!srv_hit || hit.entity != ship_b) ++srv_misses_from_exact;
                        if (cli_hit != (srv_hit && hit.entity == ship_b)) ++cli_vs_srv_misses;
                        if (srv_hit && hit.entity == ship_b) {
                            const double herr = std::hypot(hit.point.x - ex_hx, hit.point.z - ex_hz) * 1000.0;
                            max_hit_err_mm = std::max(max_hit_err_mm, herr);
                            if (herr > 5.0) ++hit_gt_5mm;
                            if (cli_hit) {
                                const double ct = cb_proj - std::sqrt(cb_proj * cb_proj - cc_val);
                                const double chx = cax + dir_x * ct;
                                const double chz = caz + dir_z * ct;
                                max_cli_vs_srv_hit_mm = std::max(max_cli_vs_srv_hit_mm, std::hypot(hit.point.x - chx, hit.point.z - chz) * 1000.0);
                                RewindHitWorld same_hit;
                                if (server.lag().raycast_world(nt->interpolation_tick, nt->interpolation_fraction,
                                                               schema::Vec3d{cax, 0.0, caz}, schema::Vec3d{dir_x, 0.0, dir_z},
                                                               50.0, same_hit, ship_a) && same_hit.entity == ship_b) {
                                    ++same_ray_hits;
                                    max_same_ray_hit_mm = std::max(max_same_ray_hit_mm, std::hypot(same_hit.point.x - chx, same_hit.point.z - chz) * 1000.0);
                                    max_off_sphere_mm = std::max(max_off_sphere_mm, std::fabs(std::hypot(same_hit.point.x - cbx, same_hit.point.z - cbz) - 3.0) * 1000.0);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    std::printf("WORLD_700KM %s sync=%d samples=%d max_srv_sep_err_mm=%.2f max_cli_sep_err_mm=%.2f shots=%d srv_misses=%d cli_vs_srv_disagree=%d hit_gt_5mm=%d max_hit_err_mm=%.2f max_cli_vs_srv_hit_mm=%.2f max_same_ray_cli_vs_srv_mm=%.2f max_off_sphere_mm=%.3f\n",
                profile, client.synchronised() ? 1 : 0, samples, max_srv_sep_err_mm, max_cli_sep_err_mm,
                shots, srv_misses_from_exact, cli_vs_srv_misses, hit_gt_5mm, max_hit_err_mm, max_cli_vs_srv_hit_mm, max_same_ray_hit_mm, max_off_sphere_mm);
    check(client.synchronised(), "client synchronised");
    check(samples == 240, "collected 240 separation samples at 700 km");
    check(max_srv_sep_err_mm <= 5.0, "server separation error <= 5 mm against exact double");
    check(max_cli_sep_err_mm <= 5.0, "client separation error <= 5 mm against exact double");
    check(shots == 320, "ran 320 grazing shots at 700 km");
    check(srv_misses_from_exact == 0 && cli_vs_srv_misses == 0, "zero misses and zero client/server disagreements");
    check(same_ray_hits == shots, "every shot along the client's own ray hits on the server");
    // a lost snapshot leaves the client a line across the gap, a grid step beside the server's; such a ray makes ten times that of it along itself
    if (loses) {
        check(hit_gt_5mm == 0 && max_hit_err_mm <= 5.0, "server rewound hit points within 5 mm of exact double");
        check(max_off_sphere_mm <= 1.0, "the server's hit point is on the ship the client drew, within the 1 mm grid");
    } else {
        check(max_same_ray_hit_mm <= 1.0, "with every snapshot the server's hit point is the client's, along the ray too");
    }
}

}  // namespace

JAGE_TEST(large_world, two_ships_at_700km_pass_precision_and_grazing_hit_tests) {
    graze_at_700km("d21", true);
    graze_at_700km("none", false);
}

JAGE_TEST(large_world, steady_prediction_and_2cm_shove_at_700km) {
    std::int64_t now = 0;
    const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
    std::vector<std::shared_ptr<LwState>> client_states;
    LocalHostOptions o;
    o.clients = 2;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.server.enter_radius = 500;
    o.server.leave_radius = 600;
    o.server.cell_size = 500;
    o.setup = [&](Session& s) {
        auto st = install_lw(s, s.client() != nullptr, origin0, 1000.0, 8.4f, 8.4f, 0.0f);
        if (s.client() != nullptr) client_states.push_back(st);
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& sw = host.server().world();
    for (int f = 0; f < 180; ++f) host.update(now += kFrame);
    const std::int32_t c0_id = host.client(0).client()->connection_id();
    const std::int32_t c1_id = host.client(1).client()->connection_id();
    check(c0_id != 0 && c1_id != 0, "both clients welcomed");
    const ecs::Entity s0 = server.spawn(lw_ship_hash(), c0_id);
    const ecs::Entity s1 = server.spawn(lw_ship_hash(), c1_id);
    sw.get<sc::WorldPosition>(s0)->ecef = origin0;
    sw.get<sc::WorldPosition>(s1)->ecef = {origin0.x + 15.0, 0.0, origin0.z};
    ecs::Entity c0_own{}, c1_own{};
    for (int f = 0; f < 180; ++f) {
        host.update(now += kFrame);
        const std::int32_t g0_id = sw.get_read<NetGhost>(s0)->id;
        const std::int32_t g1_id = sw.get_read<NetGhost>(s1)->id;
        if (g0_id != 0 && !c0_own.valid()) c0_own = find_ghost_by_id(host.client(0).world(), g0_id);
        if (g1_id != 0 && !c1_own.valid()) c1_own = find_ghost_by_id(host.client(1).world(), g1_id);
    }
    check(c0_own.valid() && c1_own.valid(), "predicted ships replicated to clients");
    if (!c0_own.valid() || !c1_own.valid()) return;
    client_states[0]->origin->set_focus(c0_own);
    client_states[1]->origin->set_focus(c1_own);
    const std::uint64_t corrections_before = host.client(0).client()->stats().corrections;
    for (int f = 0; f < 300; ++f) host.update(now += kFrame);
    const std::uint64_t steady_corrections = host.client(0).client()->stats().corrections - corrections_before;
    check(steady_corrections == 0, "zero false corrections during steady prediction at 700 km");
    host.client(0).client()->reset_correction_fields();
    sw.get<sc::WorldPosition>(s0)->ecef.x += 0.02;
    for (int f = 0; f < 60; ++f) host.update(now += kFrame);
    const std::vector<CorrectionField> fields = host.client(0).client()->correction_fields();
    bool saw_wp_ecef = false;
    bool saw_transform = false;
    for (const CorrectionField& cf : fields) {
        if (cf.component == "WorldPosition" && cf.field == "ecef") saw_wp_ecef = true;
        if (cf.component == "Transform") saw_transform = true;
    }
    check(saw_wp_ecef && !saw_transform, "2 cm server shove at 700 km attributes to WorldPosition.ecef");
}

JAGE_TEST(large_world, focus_rebase_without_pop_and_fade_across_shifts) {
    std::int64_t now = 0;
    const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
    std::shared_ptr<LwState> cli_state;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 60;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) {
        auto st = install_lw(s, s.client() != nullptr, origin0, 500.0, 60.0f, 0.0f, 0.0f);
        if (s.client() != nullptr) cli_state = st;
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ClientReplication& client = *host.client(0).client();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    for (int f = 0; f < 120; ++f) host.update(now += kFrame);
    const ecs::Entity srv_ship = server.spawn(lw_ship_hash(), client.connection_id());
    sw.get<sc::WorldPosition>(srv_ship)->ecef = origin0;
    ecs::Entity cli_ship{};
    for (int f = 0; f < 120 && !cli_ship.valid(); ++f) {
        host.update(now += kFrame);
        const std::int32_t gid = sw.get_read<NetGhost>(srv_ship)->id;
        if (gid != 0) cli_ship = find_ghost_by_id(cw, gid);
    }
    check(cli_ship.valid(), "predicted ship spawned on client");
    if (!cli_ship.valid()) return;
    cli_state->origin->set_focus(cli_ship);
    // Let initial spawn settle cleanly for 10 frames before measuring.
    for (int f = 0; f < 10; ++f) host.update(now += kFrame);
    const sc::SceneOrigin* orig0 = sc::find_scene_origin(cw);
    ecs::Query time_q(cw, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
    const auto net_time = [&] { return time_q.chunks().empty() ? NetTime{} : time_q.chunks()[0].get_read<NetTime>()[0]; };
    // the ticks the frame drew the own ship at: it goes 1 m a step, and a frame stands between the last step's two poses
    const auto drawn_tick = [&] { return static_cast<double>(net_time().server_tick.value) - 1 + static_cast<double>(net_time().server_tick_fraction); };
    const auto between = [&] { return cw.get_read<sc::WorldPosition>(cli_ship)->ecef.x - (1 - static_cast<double>(net_time().server_tick_fraction)); };
    double prev_between_x = between(), prev_tick = drawn_tick();
    double prev_drawn_x = orig0->ecef.x + static_cast<double>(cw.get_read<sc::Transform>(cli_ship)->position.x);
    std::uint64_t prev_corrections = client.stats().corrections;
    bool prev_fading = false;
    double max_local = 0.0;
    double max_non_fade_step_err_mm = 0.0;
    double max_shift_step_err_mm = 0.0;
    double max_fade_excess_mm = 0.0;
    double presented_step_before_shove = 0.0;
    bool shoved = false;
    bool fade_crossed_shift = false;
    const double fade_step_cap = static_cast<double>(client.config().correction_speed) * (1.0 / 60.0);
    for (int f = 0; f < 1800; ++f) {
        const std::uint64_t shifts_before = cli_state->origin->state().shifts;
        host.update(now += kFrame);
        const sc::WorldPosition* wp = cw.get_read<sc::WorldPosition>(cli_ship);
        const sc::Transform* tr = cw.get_read<sc::Transform>(cli_ship);
        const sc::SceneOrigin* orig = sc::find_scene_origin(cw);
        check(wp != nullptr && tr != nullptr && orig != nullptr, "ship and origin valid");
        const std::uint64_t shifts_after = cli_state->origin->state().shifts;
        const bool shifted = shifts_after > shifts_before;
        schema::Vec3 fade_pos{};
        schema::Quat fade_rot{};
        const bool now_fading = client.correction_offset(cli_ship, fade_pos, fade_rot);
        const std::uint64_t cur_corrections = client.stats().corrections;
        const bool corrected = cur_corrections != prev_corrections;
        const double world_drawn_x = orig->ecef.x + static_cast<double>(tr->position.x);
        const double drawn_step = world_drawn_x - prev_drawn_x;
        const double between_x = between(), tick = drawn_tick();
        const double expected_step = between_x - prev_between_x;
        const double err_mm = std::fabs(drawn_step - expected_step) * 1000.0;
        if (!prev_fading && !now_fading && !corrected) {
            max_non_fade_step_err_mm = std::max(max_non_fade_step_err_mm, err_mm);
            if (shifted) max_shift_step_err_mm = std::max(max_shift_step_err_mm, err_mm);
        } else {
            const double motion_step = corrected ? tick - prev_tick : expected_step;
            const double excess_mm = std::max(0.0, std::fabs(drawn_step - motion_step) - fade_step_cap) * 1000.0;
            max_fade_excess_mm = std::max(max_fade_excess_mm, excess_mm);
            if (shifted) fade_crossed_shift = true;
        }
        prev_between_x = between_x;
        prev_tick = tick;
        prev_drawn_x = world_drawn_x;
        prev_fading = now_fading;
        prev_corrections = cur_corrections;
        max_local = std::max(max_local, static_cast<double>(std::fabs(tr->position.x)));
        if (!shoved && shifts_after == 1 && tr->position.x >= 470.0f) {
            presented_step_before_shove = client.stats().presented_step_max;
            sw.get<sc::WorldPosition>(srv_ship)->ecef.x += 0.3;
            shoved = true;
        }
    }
    const std::uint64_t shifts = cli_state->origin->state().shifts;
    const double presented_step_max = client.stats().presented_step_max;
    std::printf("  focus rebase: shifts %llu, max local |x| %.1f m, max non-fade step err %.4f mm, shift step err %.4f mm, fade excess %.4f mm, presented_step_max %.4f m (cap %.4f m), fade_crossed_shift=%d\n",
                static_cast<unsigned long long>(shifts), max_local, max_non_fade_step_err_mm, max_shift_step_err_mm,
                max_fade_excess_mm, presented_step_max, fade_step_cap, fade_crossed_shift ? 1 : 0);
    check(shifts >= 3, "at least 3 floating-origin shifts occurred");
    check(max_local <= 520.0, "local Transform stayed bounded near shift_distance");
    check(max_non_fade_step_err_mm <= 5.0, "outside a fade a frame moves the ship by the way between its two times, within 5 mm");
    check(max_shift_step_err_mm <= 5.0, "and so does a frame the origin moved in");
    check(shoved && fade_crossed_shift, "shove fade actively ran across a floating-origin shift");
    check(presented_step_before_shove <= 1e-6, "zero presented_step_max across shift before shove");
    check(presented_step_max <= fade_step_cap + 1e-4, "presented_step_max stays within correction_speed * dt across shifts");
    check(max_fade_excess_mm <= 5.0, "drawn world step during fade across shift stays within correction_speed * dt + 5 mm");
}

// The own ship and the server's at 60 m/s, 60 steps and 144 frames a second, the origin following the own one: a frame moves both by the same
// way, also where the origin moved inside its step. A pose kept from before the move made that step a jump, drawn at its end.
JAGE_TEST(large_world, a_frame_between_steps_moves_every_ship_the_same_way_across_shifts) {
    std::int64_t now = 0;
    double frames = 0;
    constexpr double kFps = 144, kWay = 60 / kFps;
    const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
    std::shared_ptr<LwState> cli_state;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 60;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) {
        auto st = install_lw(s, s.client() != nullptr, origin0, 100.0, 60.0f, 0.0f, 0.0f);
        if (s.client() != nullptr) cli_state = st;
    };
    LocalHost host(o);
    ServerReplication& server = *host.server().server();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    const auto run = [&](int count) {
        for (int f = 0; f < count; ++f) {
            frames += 1;
            now = static_cast<std::int64_t>(frames * 1e9 / kFps);
            host.update(now);
        }
    };
    run(288);
    const ecs::Entity own = server.spawn(lw_ship_hash(), host.client(0).client()->connection_id());
    const ecs::Entity other = server.spawn(lw_ship_hash());
    sw.get<sc::WorldPosition>(own)->ecef = origin0;
    sw.get<sc::WorldPosition>(other)->ecef = {origin0.x, 0.0, origin0.z + 20.0};
    sw.get<LwHelm>(other)->vx = 60.0f;
    run(288);
    const ecs::Entity drawn[2] = {find_ghost_by_id(cw, sw.get_read<NetGhost>(own)->id), find_ghost_by_id(cw, sw.get_read<NetGhost>(other)->id)};
    check(drawn[0].valid() && drawn[1].valid(), "the client has both ships");
    if (!drawn[0].valid() || !drawn[1].valid()) return;
    cli_state->origin->set_focus(drawn[0]);
    run(288);
    const std::uint64_t shifts = cli_state->origin->state().shifts;
    double last[2] = {}, worst[2] = {};
    for (int f = 0; f < 1440; ++f) {
        run(1);
        const sc::SceneOrigin* at = sc::find_scene_origin(cw);
        for (int k = 0; k < 2; ++k) {
            const double x = at->ecef.x + static_cast<double>(cw.get_read<sc::Transform>(drawn[k])->position.x);
            if (f > 0) worst[k] = std::max(worst[k], std::fabs((x - last[k]) / kWay - 1));
            last[k] = x;
        }
    }
    const std::uint64_t moved = cli_state->origin->state().shifts - shifts;
    std::printf("  %llu origin moves: the way of a frame differs by at most %.3f %% (own) and %.3f %% (the server's)\n", static_cast<unsigned long long>(moved), worst[0] * 100, worst[1] * 100);
    check(moved >= 5, "the origin moved at least five times");
    check(worst[0] < 0.01 && worst[1] < 0.01, "every frame moves both ships by the same way, within one percent");
}

JAGE_TEST(large_world, transform_only_root_ghost_and_space_mismatch_refused) {
    DiagCapture diag;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ServerReplication& srv = *host.server().server();
    // Registering a Transform-only root prefab must fail with Error.
    const ecs::Entity bad_prefab = sw.create<sc::Transform>();
    GhostConfig bad_cfg;
    bad_cfg.name = "lw.bad_root";
    check(!srv.register_prefab(bad_prefab, bad_cfg), "server refuses Transform-only root prefab in Flat world");
    check(diag.count_errors("Transform without WorldPosition") == 1, "emits one Error naming the rule");
    // Ad-hoc Transform-only root entity is also refused and never reaches the client.
    const ecs::Entity bad_adhoc = sw.create<sc::Transform, NetGhost>();
    sw.get<sc::Transform>(bad_adhoc)->position = {10, 0, 10};
    auto make_rigged = [](ecs::World& w) {
        const ecs::Entity root = w.create<sc::WorldPosition, sc::Transform>();
        const ecs::Entity child = w.create<sc::Transform>();
        w.get<sc::Transform>(child)->position = {0, 2, 0};
        ecs::set_parent(w, child, root);
        return root;
    };
    GhostConfig rigged_cfg;
    rigged_cfg.name = "lw.rigged";
    const std::uint64_t rigged_hash = jage::core::fnv1a64("lw.rigged") & ~(std::uint64_t{1} << 63);
    check(srv.register_prefab(make_rigged(sw), rigged_cfg), "server accepts WorldPosition root prefab with Transform-only child");
    check(host.client(0).client()->register_prefab(make_rigged(host.client(0).world()), rigged_cfg), "client registers rigged prefab");
    const ecs::Entity good_root = srv.spawn(rigged_hash);
    sw.get<sc::WorldPosition>(good_root)->ecef = {700'000.0, 0.0, 700'000.0};
    for (int f = 0; f < 120; ++f) host.update(now += kFrame);
    const std::int32_t good_id = sw.get_read<NetGhost>(good_root)->id;
    const std::int32_t bad_id = sw.get_read<NetGhost>(bad_adhoc)->id;
    const ecs::Entity cli_root = good_id != 0 ? host.client(0).client()->ghost_entity(good_id) : ecs::Entity{};
    check(cli_root.valid(), "WorldPosition root replicated");
    check(cli_root.valid() && ecs::children_of(host.client(0).world(), cli_root).size() == 1, "Transform-only child replicated in prefab subtree");
    check(bad_id == 0 || !host.client(0).client()->ghost_entity(bad_id).valid(), "Transform-only ad-hoc root refused");
    check(diag.count_errors("Transform without WorldPosition") == 2, "ad-hoc refusal told once per type");

    // Client with Geodetic SceneOrigin connecting to a Flat server must close with VersionMismatch.
    std::int64_t now2 = 0;
    LocalHostOptions o2;
    o2.clients = 1;
    o2.hz = 30;
    o2.profile = "none";
    o2.clock = [&now2] { return now2; };
    o2.server.world_space = sc::WorldSpace::Flat;
    o2.setup = [](Session& s) {
        if (s.client() != nullptr) {
            const ecs::Entity orig = s.world().create<sc::SceneOrigin>();
            s.world().get<sc::SceneOrigin>(orig)->space = sc::WorldSpace::Geodetic;
        }
    };
    LocalHost host2(o2);
    for (int f = 0; f < 180; ++f) host2.update(now2 += kFrame);
    const NetConnection* conn = host2.client(0).world().get_read<NetConnection>(host2.client(0).client()->connection());
    check(conn != nullptr && conn->state == NetLinkState::Disconnected && conn->reason == NetDisconnectReason::VersionMismatch,
          "world-space mismatch closes client with VersionMismatch");
    check(diag.count_errors("world space mismatch") >= 1, "world-space mismatch emits an Error");
}

// A client that turned such a ghost away had no base for the snapshots after it, and froze. The three ways one reaches it: parented on the server
// alone, the server's space named after it went out, the client's own origin made after the Welcome.
JAGE_TEST(large_world, a_ghost_by_its_transform_alone_spawns_and_every_snapshot_after_it_applies) {
    enum class Way { ParentOnServer, SpaceAfterSpawn, OriginAfterWelcome };
    for (const Way way : {Way::ParentOnServer, Way::SpaceAfterSpawn, Way::OriginAfterWelcome}) {
        DiagCapture diag;
        std::int64_t now = 0;
        std::unique_ptr<geo::FloatingOrigin> origin;
        LocalHostOptions o;
        o.clients = way == Way::SpaceAfterSpawn ? 0 : 1;
        o.hz = 30;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.world_space = way == Way::ParentOnServer ? sc::WorldSpace::Flat : sc::WorldSpace::Local;
        o.setup = [](Session& s) {
            if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
        };
        LocalHost host(o);
        ecs::World& sw = host.server().world();
        ServerReplication& srv = *host.server().server();
        const auto frames = [&](int n) { for (int f = 0; f < n; ++f) host.update(now += kFrame); };
        const ecs::Entity other = sw.create<sc::WorldPosition, sc::Transform, NetGhost>();
        ecs::Entity alone{};
        const auto spawn_alone = [&] {
            alone = sw.create<sc::Transform, NetGhost>();
            if (way == Way::ParentOnServer) ecs::set_parent(sw, alone, sw.create<sc::WorldPosition, sc::Transform>());
        };
        if (way != Way::OriginAfterWelcome) spawn_alone();
        frames(60);
        if (way == Way::SpaceAfterSpawn) {
            srv.set_world_space(sc::WorldSpace::Flat);
            (void)host.add_client();
        }
        if (way == Way::OriginAfterWelcome) {
            origin = geo::FloatingOrigin::flat(host.client(0).simulation(), {}, 5000.0);
            frames(2);
            spawn_alone();
        }
        frames(90);
        const ecs::World& cw = host.client(0).world();
        const ClientReplication& cli = *host.client(0).client();
        const ecs::Entity ghost = cli.ghost_entity(srv.ghost_info(alone).id), beside = cli.ghost_entity(srv.ghost_info(other).id);
        check(ghost.valid() && beside.valid(), "both ghosts stand on the client");
        if (!ghost.valid() || !beside.valid()) continue;
        double worst = 0;
        for (int round = 1; round <= 3; ++round) {
            sw.get<sc::Transform>(alone)->position = {static_cast<float>(round), 2, 0};
            sw.get<sc::WorldPosition>(other)->ecef = {0, 0, static_cast<double>(round)};
            frames(45);
            worst = std::max({worst, std::fabs(static_cast<double>(cw.get_read<sc::Transform>(ghost)->position.x) - round), std::fabs(cw.get_read<sc::WorldPosition>(beside)->ecef.z - round)});
        }
        std::printf("    way %d: at most %.4f m behind after each move; told %zu times\n", static_cast<int>(way), worst, diag.count(jage::core::Severity::Warning, "by its Transform alone"));
        check(worst < 0.02, "the snapshots after the ghost keep applying");
        check(diag.count(jage::core::Severity::Warning, "by its Transform alone") == 1, "said once");
    }
}

// Its Parent stays on the server, so a chest set on a ship while the game runs went out at the place it was taken from
JAGE_TEST(large_world, a_ghost_parented_at_run_time_goes_out_where_its_parent_carries_it) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [](Session& s) {
        const ecs::Entity prefab = s.world().create<sc::WorldPosition, sc::Transform>();
        GhostConfig cfg;
        cfg.name = "lw.carried";
        if (ServerReplication* r = s.server()) (void)r->register_prefab(prefab, cfg);
        if (ClientReplication* c = s.client()) {
            (void)c->register_prefab(prefab, cfg);
            s.world().add(c->connection(), ecs::type_id<NetInGame>());
        }
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ServerReplication& srv = *host.server().server();
    const std::uint64_t type = jage::core::fnv1a64("lw.carried") & ~(std::uint64_t{1} << 63);
    const ecs::Entity ship = srv.spawn(type), chest = srv.spawn(type);
    sw.get<sc::WorldPosition>(ship)->ecef = {700'000.0, 0, 700'000.0};
    sw.get<sc::WorldPosition>(chest)->ecef = {700'050.0, 0, 700'000.0};
    for (int f = 0; f < 90; ++f) host.update(now += kFrame);
    ecs::set_parent(sw, chest, ship);
    sw.get<sc::Transform>(chest)->position = {2, 1, 0};
    for (int f = 0; f < 60; ++f) {
        sw.get<sc::WorldPosition>(ship)->ecef.z += 0.1;
        host.update(now += kFrame);
    }
    for (int f = 0; f < 45; ++f) host.update(now += kFrame);
    const ecs::World& cw = host.client(0).world();
    const ecs::Entity ship_here = host.client(0).client()->ghost_entity(srv.ghost_info(ship).id), chest_here = host.client(0).client()->ghost_entity(srv.ghost_info(chest).id);
    check(ship_here.valid() && chest_here.valid(), "both ghosts stand on the client");
    if (!ship_here.valid() || !chest_here.valid()) return;
    const schema::Vec3d at = cw.get_read<sc::WorldPosition>(ship_here)->ecef;
    const double off = vec3d_dist(cw.get_read<sc::WorldPosition>(chest_here)->ecef, {at.x + 2, at.y + 1, at.z});
    std::printf("    the chest %.4f m from its place on the ship\n", off);
    check(off < 0.005, "the chest goes where the ship carries it");
}

JAGE_TEST(large_world, a_geodetic_client_without_an_origin_says_so_once) {
    DiagCapture diag;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Geodetic;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    const schema::Vec3d kiel = jage::core::geo::to_ecef({54.3, 10.1, 0});
    ecs::Entity ships[2]{};
    for (ecs::Entity& s : ships) {
        s = sw.create<sc::WorldPosition, sc::Transform, NetGhost>();
        sw.get<sc::WorldPosition>(s)->ecef = kiel;
    }
    for (int f = 0; f < 120; ++f) host.update(now += kFrame);
    const ecs::Entity here = host.client(0).client()->ghost_entity(host.server().server()->ghost_info(ships[0]).id);
    check(here.valid() && vec3d_dist(host.client(0).world().get_read<sc::WorldPosition>(here)->ecef, kiel) < 0.01, "the ghost carries its place");
    check(diag.count_errors("no SceneOrigin to place it by") == 1, "that nothing places it is said once");
}

// The space a Welcome gives a client's world is that server's: the next server may name another
JAGE_TEST(large_world, a_client_of_a_flat_server_switches_to_a_local_one) {
    if (!jage::test::require_udp()) return;
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [](Session& s) {
        if (ClientReplication* c = s.client()) s.world().add(c->connection(), ecs::type_id<NetInGame>());
    };
    LocalHost host(o);
    for (int f = 0; f < 90; ++f) host.update(now += kFrame);
    check(sc::world_space(host.client(0).world()) == sc::WorldSpace::Flat, "the Flat server's space");
    SessionOptions so;
    so.role = NetRole::Server;
    so.hz = 30;
    so.clock = [&now] { return now; };
    so.name = "local";
    Session second(so);
    check(jage::replication::host(second, "local"), "a second server is hosted");
    std::string error;
    check(second.listen_udp(jage::net::Address::ipv4(127, 0, 0, 1, 0), error), "it listens on UDP");
    const ecs::Entity box = second.world().create<sc::Transform, NetGhost>();
    second.world().get<sc::Transform>(box)->position = {3, 0, 0};
    const jage::net::Address addr = second.listen_address();
    std::array<std::uint8_t, jage::net::kConnectTokenBytes> token{};
    jage::net::TokenRequest req;
    req.client_id = 300;
    req.now_unix = static_cast<std::uint64_t>(jage::platform::wall_ns() / 1'000'000'000);
    req.expire_seconds = req.timeout_seconds = jage::test::kNetworkBudgetSeconds;
    req.servers = std::span<const jage::net::Address>(&addr, 1);
    req.key_id = kLocalKeyId;
    check(jage::net::issue_connect_token(local_token_key(), req, token), "a token is issued");
    check(host.client(0).switch_server(token, error), "the client switches");
    ecs::Entity ghost{};
    const std::int64_t until = jage::platform::monotonic_ns() + std::int64_t{jage::test::kNetworkBudgetSeconds} * 1'000'000'000;
    while (!ghost.valid() && jage::platform::monotonic_ns() < until) {
        host.client(0).update(now += kFrame);
        second.update(now);
        jage::platform::sleep_ns(2'000'000);
        const std::int32_t id = second.server()->ghost_info(box).id;
        if (id != 0) ghost = host.client(0).client()->ghost_entity(id);
    }
    const NetConnection* conn = host.client(0).world().get_read<NetConnection>(host.client(0).client()->connection());
    check(ghost.valid() && conn != nullptr && conn->state != NetLinkState::Disconnected, "the Local server's ghost stands on the client");
    check(sc::world_space(host.client(0).world()) == sc::WorldSpace::Local, "the world has that server's space");
}

// The authority read and wrote a WorldPosition body's Transform alone, which nothing reads back: no jump was seen and none corrected
JAGE_TEST(large_world, authority_holds_a_body_with_a_world_position) {
    for (const sc::WorldSpace space : {sc::WorldSpace::Flat, sc::WorldSpace::Geodetic}) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.hz = 30;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.world_space = space;
        o.setup = [](Session& s) { (void)install_lw(s, false, {}, 0, 0, 0, 0); };
        LocalHost host(o);
        ServerReplication& srv = *host.server().server();
        Authority& authority = srv.authority();
        ecs::World& sw = host.server().world();
        for (int f = 0; f < 90; ++f) host.update(now += kFrame);
        const ecs::Entity ship = srv.spawn(lw_ship_hash(), host.client(0).client()->connection_id());
        const schema::Vec3d start = space == sc::WorldSpace::Flat ? schema::Vec3d{700'000.0, 0.0, 700'000.0} : jage::core::geo::to_ecef({54.3, 10.1, 0});
        sw.get<sc::WorldPosition>(ship)->ecef = start;
        const auto step = [&] {
            const NetTick from = srv.tick();
            do { host.update(now += kFrame); } while (srv.tick() == from);
        };
        const auto saw = [&](CheckKind k) {
            return std::any_of(authority.this_tick().begin(), authority.this_tick().end(), [&](const Violation& v) { return v.kind == k && v.tick == srv.tick().value; });
        };
        const auto at = [&] { return sw.get_read<sc::WorldPosition>(ship)->ecef; };
        const auto policy = [&](std::string_view json) {
            std::string error;
            check(authority.set_policy(json, error), error);
        };
        for (int i = 0; i < 5; ++i) step();
        policy(R"({"classes":{"default":{"max_step":8}},"checks":{"teleport":{"respond":"correct"}}})");
        for (int i = 0; i < 3; ++i) step();
        const schema::Vec3d before = at();
        sw.get<sc::WorldPosition>(ship)->ecef.y += 50;
        step();
        check(saw(CheckKind::Teleport) && vec3d_dist(at(), before) == 0, "an unannounced jump is put back, bit for bit");
        authority.allow(ship, CheckKind::Teleport, 2);
        sw.get<sc::WorldPosition>(ship)->ecef.y += 50;
        step();
        check(!saw(CheckKind::Teleport) && std::fabs(vec3d_dist(at(), before) - 50) < 1e-6, "an announced one is accepted");
        // up is the ground's normal where the body stands: a metre a tick up is a climb, a metre along the ground is none
        policy(R"({"classes":{"default":{"max_vertical_speed":5,"window_ticks":1}},"checks":{"movement.vertical":{"respond":"correct"}}})");
        for (int i = 0; i < 3; ++i) step();
        const schema::Vec3d stood = at();
        schema::Vec3d up{0, 1, 0}, along{1, 0, 0};
        if (space == sc::WorldSpace::Geodetic) {
            const jage::core::geo::Mat3d local = jage::core::geo::transpose(jage::core::geo::engine_rotation(jage::core::geo::enu_frame_at(stood)));
            up = jage::core::geo::mul(local, up);
            along = jage::core::geo::mul(local, along);
        }
        sw.get<sc::WorldPosition>(ship)->ecef = {stood.x + along.x, stood.y + along.y, stood.z + along.z};
        step();
        check(!saw(CheckKind::Movement) && std::fabs(vec3d_dist(at(), stood) - 1) < 1e-6, "a metre along the ground is no climb");
        const schema::Vec3d beside = at();
        sw.get<sc::WorldPosition>(ship)->ecef = {beside.x + up.x, beside.y + up.y, beside.z + up.z};
        step();
        check(saw(CheckKind::Movement) && vec3d_dist(at(), beside) < 1e-6, "a climb of a metre a tick is put back");
    }
}

// A neighbour zone's copy of a walker is asked for its place in the call that made it: its Transform travels by its scale alone, no system ran
JAGE_TEST(large_world, a_neighbours_mirror_is_at_its_world_place_right_after_the_restore) {
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) { (void)install_lw(s, false, {}, 5000.0, 0.0f, 0.0f, 0.0f); };
    LocalHost west(o), east(o);
    ServerReplication &from = *west.server().server(), &to = *east.server().server();
    ecs::World &ww = west.server().world(), &ew = east.server().world();
    const ecs::Entity ship = from.spawn(lw_ship_hash(), 1);
    ecs::Entity copy{};
    for (const schema::Vec3d& place : {schema::Vec3d{700'123.25, 4, 399'999.5}, schema::Vec3d{700'124.75, 4, 400'001.0}}) {
        ww.get<sc::WorldPosition>(ship)->ecef = place;
        const std::vector<std::uint8_t> bytes = from.peer_snapshot(ship);
        const ecs::Entity e = to.peer_mirror(copy, bytes);
        check(e.valid() && (!copy.valid() || e == copy), "the neighbour takes the walker, the second time into the same copy");
        if (!e.valid()) return;
        copy = e;
        schema::Vec3d at{};
        check(sc::place_of(ew, copy, at) && vec3d_dist(at, place) < 1e-3, "the copy is where the walker is");
        const NetOwner* owner = ew.get_read<NetOwner>(copy);
        check(owner == nullptr || owner->connection == 0, "and it is nobody's there: the owner's number counts at home alone");
    }
}

// The history of a WorldPosition ghost is in the world's coordinates, the ghost gone or not; a rewound one stands there by its Transform too
JAGE_TEST(large_world, the_lag_history_keeps_a_world_place_over_a_shift_and_poses_it_through_the_origin) {
    ecs::World w;
    const ecs::Entity origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    w.get<sc::SceneOrigin>(origin)->ecef = {700'000.0, 0, 700'000.0};
    LagCompensation lag(8);
    lag.set_world_space(sc::WorldSpace::Flat);
    lag.watch_origin(w);
    const ecs::Entity gone = w.create<sc::WorldPosition, sc::Transform>(), ship = w.create<sc::WorldPosition, sc::Transform>(), loose = w.create<sc::Transform>();
    const schema::Vec3d gone_at{700'010.0, 1, 700'000.0}, ship_at{700'020.0, 1, 700'000.0};
    NetHitShape sphere;
    sphere.radius = 1;
    lag.begin(NetTick{1}, 3);
    lag.add_world(0, gone, 1, gone_at, {}, 1, 0, sphere, false);
    lag.add_world(1, ship, 2, ship_at, {}, 1, 0, sphere, false);
    lag.add(2, loose, 3, {30, 1, 0}, {}, 1, 0, sphere, false);
    lag.end();
    w.destroy(gone);
    w.get<sc::SceneOrigin>(origin)->ecef.x += 777.75;
    (void)sc::place_root(w, ship, {{700'500.0, 1, 700'000.0}, {}});
    w.get<sc::Transform>(loose)->position = {30 - 777.75f, 1, 0};
    schema::Vec3d at{};
    check(lag.position_world(NetTick{1}, gone, at) && vec3d_dist(at, gone_at) == 0, "a despawned ghost's world place moves with no origin");
    check(lag.position_world(NetTick{1}, loose, at) && std::fabs(at.x - (30 - 777.75)) < 1e-6, "a place in the origin's frame is mapped");
    {
        const LagCompensation::Scope scope(lag, w, NetTick{1});
        check(vec3d_dist(w.get_read<sc::WorldPosition>(ship)->ecef, ship_at) == 0 && w.get_read<sc::Transform>(ship)->position.x == 20 - 777.75f, "a rewound ship stands at its place in both components");
    }
    check(w.get_read<sc::WorldPosition>(ship)->ecef.x == 700'500.0 && w.get_read<sc::Transform>(ship)->position.x == 500 - 777.75f, "and after the scope where it is");
}

JAGE_TEST(large_world, net_stand_in_survives_1km_origin_shift) {
    std::int64_t now = 0;
    const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
    std::shared_ptr<LwState> cli_state;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) {
        auto st = install_lw(s, s.client() != nullptr, origin0, 5000.0, 0.0f, 0.0f, 0.0f);
        if (s.client() != nullptr) cli_state = st;
    };
    LocalHost host(o);
    ServerReplication& srv = *host.server().server();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& cli = *host.client(0).client();
    for (int f = 0; f < 120; ++f) host.update(now += kFrame);
    const ecs::Entity srv_ship = srv.spawn(lw_ship_hash(), cli.connection_id());
    sw.get<sc::WorldPosition>(srv_ship)->ecef = {700'010.0, 0.0, 700'020.0};
    ecs::Entity cli_ship{};
    for (int f = 0; f < 120 && !cli_ship.valid(); ++f) {
        host.update(now += kFrame);
        const std::int32_t gid = sw.get_read<NetGhost>(srv_ship)->id;
        if (gid != 0) cli_ship = find_ghost_by_id(cw, gid);
    }
    check(cli_ship.valid(), "owned ship spawned");
    if (!cli_ship.valid()) return;
    // Induce a small correction fade on the client, then enter begin_switch() while fading.
    sw.get<sc::WorldPosition>(srv_ship)->ecef.x += 0.4;
    schema::Vec3 fade_pos{};
    schema::Quat fade_rot{};
    bool was_fading = false;
    for (int f = 0; f < 15; ++f) {
        host.update(now += kFrame);
        if (cli.correction_offset(cli_ship, fade_pos, fade_rot)) {
            was_fading = true;
            break;
        }
    }
    const sc::WorldPosition wp_before = *cw.get_read<sc::WorldPosition>(cli_ship);
    const schema::Vec3d expected_world{wp_before.ecef.x + (was_fading ? static_cast<double>(fade_pos.x) : 0.0),
                                       wp_before.ecef.y + (was_fading ? static_cast<double>(fade_pos.y) : 0.0),
                                       wp_before.ecef.z + (was_fading ? static_cast<double>(fade_pos.z) : 0.0)};
    cli.begin_switch();
    check(cw.alive(cli_ship) && cw.has<NetStandIn>(cli_ship), "owned ship became NetStandIn");
    // Shift floating origin by 1 km east while stand-in is live.
    cli_state->origin->request({origin0.x + 1000.0, origin0.y, origin0.z});
    (void)host.client(0).simulation().run(1);
    const sc::WorldPosition* wp_after = cw.get_read<sc::WorldPosition>(cli_ship);
    const sc::Transform* tr_after = cw.get_read<sc::Transform>(cli_ship);
    check(wp_after != nullptr && tr_after != nullptr, "stand-in retains WorldPosition and Transform");
    check(vec3d_dist(wp_after->ecef, expected_world) < 1e-4, "stand-in kept exact folded WorldPosition across 1 km shift");
    const double expected_local_x = expected_world.x - (origin0.x + 1000.0);
    check(std::fabs(static_cast<double>(tr_after->position.x) - expected_local_x) < 1e-3, "stand-in Transform shifted cleanly by -1000 m");
}

JAGE_TEST(large_world, in_flight_command_and_event_across_origin_shift) {
    std::int64_t now = 0;
    const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
    std::shared_ptr<LwState> cli_state;
    LocalHostOptions o;
    o.clients = 1;
    o.hz = 30;
    o.profile = "d21";
    o.clock = [&now] { return now; };
    o.server.world_space = sc::WorldSpace::Flat;
    o.setup = [&](Session& s) {
        auto st = install_lw(s, s.client() != nullptr, origin0, 500.0, 20.0f, 0.0f, 0.0f);
        if (s.client() != nullptr) cli_state = st;
    };
    LocalHost host(o);
    ServerReplication& srv = *host.server().server();
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& cli = *host.client(0).client();
    for (int f = 0; f < 180; ++f) host.update(now += kFrame);
    const ecs::Entity srv_ship = srv.spawn(lw_ship_hash(), cli.connection_id());
    sw.get<sc::WorldPosition>(srv_ship)->ecef = origin0;
    ecs::Entity cli_ship{};
    for (int f = 0; f < 180 && !cli_ship.valid(); ++f) {
        host.update(now += kFrame);
        const std::int32_t gid = sw.get_read<NetGhost>(srv_ship)->id;
        if (gid != 0) cli_ship = find_ghost_by_id(cw, gid);
    }
    check(cli_ship.valid(), "ship spawned under D21 latency");
    if (!cli_ship.valid()) return;
    cli_state->origin->set_focus(cli_ship);
    const LwTargetEvent sent{{701'234.567, 12.5, 699'876.543}, 42};
    check(cli.send_event(ecs::type_id<LwTargetEvent>(), &sent, true), "client sent world-coordinate event");
    // Immediately shift origin by 1 km while the event and commands are in flight.
    cli_state->origin->request({origin0.x + 1000.0, origin0.y, origin0.z});
    bool got_event = false;
    LwTargetEvent arrived{};
    for (int f = 0; f < 180; ++f) {
        host.update(now += kFrame);
        for (const ReceivedEvent& ev : srv.received()) {
            if (ev.type == ecs::type_id<LwTargetEvent>() && ev.value.size() == sizeof(LwTargetEvent)) {
                std::memcpy(&arrived, ev.value.data(), sizeof arrived);
                got_event = true;
            }
        }
    }
    check(got_event && arrived.seq == 42 && vec3d_dist(arrived.target, sent.target) < 1e-6,
          "in-flight Vec3d event arrived intact across 1 km origin shift");
    check(sw.get_read<sc::WorldPosition>(srv_ship)->ecef.x > origin0.x + 40.0, "in-flight commands kept moving server ship");
}

JAGE_TEST(large_world, interest_700km_flat_geodetic_3d_and_lag_enu) {
    // 1. Flat 700 km interest.
    Interest flat_idx(200.0f);
    flat_idx.use_geodetic(false);
    const schema::Vec3d p0{700'000.0, 0.0, 700'000.0};
    const schema::Vec3d p1{700'050.0, 0.0, 700'000.0};
    const schema::Vec3d p2{705'000.0, 0.0, 700'000.0};
    const InterestGhost flat_ghosts[3] = {
        {0, {}, true, p0, true},
        {1, {}, true, p1, true},
        {2, {}, true, p2, true},
    };
    flat_idx.rebuild(flat_ghosts);
    std::vector<std::uint32_t> out;
    flat_idx.query_world(p0, 200.0, out);
    std::sort(out.begin(), out.end());
    check(out.size() == 2 && out[0] == 0 && out[1] == 1, "Flat 700 km interest finds near ghosts and excludes 5 km ghost");

    // 2. Geodetic ECEF 3D interest at (lat=45, lon=0).
    Interest geo_idx(200.0f);
    geo_idx.use_geodetic(true);
    const jage::core::Vec3d g0 = jage::core::geo::to_ecef({45.0, 0.0, 0.0});
    const jage::core::geo::LocalFrame frame = jage::core::geo::enu_frame_at(g0);
    const jage::core::Vec3d g1 = jage::core::geo::from_local(frame, {0.0, 50.0, -50.0});
    const jage::core::Vec3d g2 = jage::core::geo::from_local(frame, {0.0, 5000.0, 0.0});
    const InterestGhost geo_ghosts[3] = {
        {0, {}, true, g0, true},
        {1, {}, true, g1, true},
        {2, {}, true, g2, true},
    };
    geo_idx.rebuild(geo_ghosts);
    out.clear();
    geo_idx.query_world(g0, 200.0, out);
    std::sort(out.begin(), out.end());
    check(out.size() == 2 && out[0] == 0 && out[1] == 1, "Geodetic 3D ECEF interest separates vertical 50 m vs 5 km");

    // 3. Geodetic LagCompensation capsule rotated by enu_frame_at(body.position).
    LagCompensation lag(16);
    lag.set_world_space(sc::WorldSpace::Geodetic);
    const HitCapsule caps[1] = {HitCapsule{{0.0f, 1.0f, 0.0f}, {0.0f, 2.0f, 0.0f}, 0.25f, 7}};
    const std::uint32_t rig = lag.add_rig(caps);
    const jage::core::Vec3d b_ecef = jage::core::geo::to_ecef({45.0, 30.0, 0.0});
    const jage::core::geo::LocalFrame b_frame = jage::core::geo::enu_frame_at(b_ecef);
    const ecs::Entity e = ecs::Entity::from_id(77);
    for (std::uint32_t t = 1; t <= 4; ++t) {
        lag.begin(NetTick{t}, 1);
        lag.add_world(0, e, 1, b_ecef, schema::Quatd{}, 1.0f, rig, NetHitShape{}, false);
        lag.end();
    }
    // Fire a ray in ECEF passing through local (0, 1.5, 0) from local (-5, 1.5, 0) towards +east.
    const jage::core::Vec3d ray_from = jage::core::geo::from_local(b_frame, {-5.0, 1.5, 0.0});
    const jage::core::Vec3d ray_to = jage::core::geo::from_local(b_frame, {5.0, 1.5, 0.0});
    const jage::core::Vec3d ray_dir{(ray_to.x - ray_from.x) * 0.1, (ray_to.y - ray_from.y) * 0.1, (ray_to.z - ray_from.z) * 0.1};
    RewindHitWorld hit;
    check(lag.raycast_world(NetTick{3}, 1.0f, ray_from, ray_dir, 10.0, hit) && hit.entity == e && hit.zone == 7,
          "Geodetic lag raycast hits ENU-oriented capsule in ECEF");
}

JAGE_TEST(large_world, determinism_across_shift_distance_100m_vs_5000m) {
    jage::physics::link_physics_components();
    const bool jobs_were_started = jage::jobs::started();
    const unsigned prev_workers = jage::jobs::worker_count();
    struct DetResult {
        sc::WorldPosition ship_wp{};
        sc::WorldPosition body_wp{};
        std::uint64_t physics_hash = 0;
        std::uint64_t shifts = 0;
    };
    auto run_with = [](double shift_distance, unsigned workers) -> DetResult {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        std::int64_t now = 0;
        const schema::Vec3d origin0{700'000.0, 0.0, 700'000.0};
        std::shared_ptr<LwState> cli_state;
        ecs::Entity phys_body{};
        LocalHostOptions o;
        o.clients = 1;
        o.hz = 30;
        o.profile = "none";
        o.clock = [&now] { return now; };
        o.server.world_space = sc::WorldSpace::Flat;
        o.setup = [&](Session& s) {
            auto st = install_lw(s, s.client() != nullptr, origin0, shift_distance, 30.0f, 15.0f, 0.02f);
            if (s.client() != nullptr) {
                cli_state = st;
                ecs::World& w = s.world();
                const ecs::Entity floor_e = w.create<sc::WorldPosition, sc::Transform, jage::physics::Collider>();
                w.get<sc::WorldPosition>(floor_e)->ecef = {origin0.x + 250.0, -0.5, origin0.z + 125.0};
                w.get<jage::physics::Collider>(floor_e)->size = {1000.0f, 1.0f, 1000.0f};
                phys_body = w.create<sc::WorldPosition, sc::Transform, jage::physics::RigidBody, jage::physics::Collider>();
                w.get<sc::WorldPosition>(phys_body)->ecef = {origin0.x, 4.0, origin0.z};
                auto* rb = w.get<jage::physics::RigidBody>(phys_body);
                rb->motion = jage::physics::MotionType::Dynamic;
                rb->mass = 100.0f;
                rb->linear_velocity = {20.0f, 2.0f, 10.0f};
                rb->allow_sleep = false;
                w.get<jage::physics::Collider>(phys_body)->size = {2.0f, 1.0f, 2.0f};
                constexpr std::uint64_t kSlippery = 0x1340;
                jage::physics::bind_material(kSlippery, {{}, 0.05f, 0});
                w.get<jage::physics::Collider>(phys_body)->material.id = kSlippery;
                sim::System pstep;
                pstep.name = "lw.physics";
                pstep.subsystem = "lw";
                pstep.group = schema::SystemGroup::LateSimulation;
                pstep.main = [](ecs::World& pw, const sim::Tick& tick, void*) {
                    jage::physics::step(pw, static_cast<float>(tick.dt));
                };
                (void)s.simulation().add(std::move(pstep));
            }
        };
        LocalHost host(o);
        ServerReplication& srv = *host.server().server();
        ecs::World& sw = host.server().world();
        ecs::World& cw = host.client(0).world();
        for (int f = 0; f < 120; ++f) host.update(now += kFrame);
        const ecs::Entity srv_ship = srv.spawn(lw_ship_hash(), host.client(0).client()->connection_id());
        sw.get<sc::WorldPosition>(srv_ship)->ecef = origin0;
        ecs::Entity cli_ship{};
        for (int f = 0; f < 120 && !cli_ship.valid(); ++f) {
            host.update(now += kFrame);
            const std::int32_t gid = sw.get_read<NetGhost>(srv_ship)->id;
            if (gid != 0) cli_ship = find_ghost_by_id(cw, gid);
        }
        check(cli_ship.valid(), "determinism ship spawned");
        DetResult out{};
        if (!cli_ship.valid()) return out;
        cli_state->origin->set_focus(cli_ship);
        for (int f = 0; f < 900; ++f) host.update(now += kFrame);
        out.shifts = cli_state->origin->state().shifts;
        out.ship_wp = *cw.get_read<sc::WorldPosition>(cli_ship);
        out.body_wp = *cw.get_read<sc::WorldPosition>(phys_body);
        out.physics_hash = jage::physics::state_hash(cw);
        jage::physics::release(cw);
        return out;
    };
    const DetResult a = run_with(100.0, 1);
    const DetResult b = run_with(5000.0, 1);
    const DetResult c = run_with(100.0, 4);
    jage::jobs::stop();
    if (jobs_were_started) jage::jobs::start(prev_workers);
    std::printf("  determinism: 100 m (1w) -> %llu shifts hash 0x%016llx body (%.2f, %.2f, %.2f), 5000 m (1w) -> %llu shifts hash 0x%016llx, 100 m (4w) -> %llu shifts hash 0x%016llx\n",
                static_cast<unsigned long long>(a.shifts), static_cast<unsigned long long>(a.physics_hash),
                a.body_wp.ecef.x, a.body_wp.ecef.y, a.body_wp.ecef.z,
                static_cast<unsigned long long>(b.shifts), static_cast<unsigned long long>(b.physics_hash),
                static_cast<unsigned long long>(c.shifts), static_cast<unsigned long long>(c.physics_hash));
    check(a.shifts >= 3 && b.shifts == 0 && c.shifts == a.shifts, "100 m shifted multiple times and 5000 m shifted zero times");
    check(a.body_wp.ecef.x > 700'050.0 && std::fabs(a.body_wp.ecef.y - 0.5) < 0.1, "dynamic Jolt body landed and slid across 700 km floor");
    check(std::memcmp(&a.ship_wp, &b.ship_wp, sizeof a.ship_wp) == 0, "ship WorldPosition bits identical across shift_distance");
    check(std::memcmp(&a.body_wp, &b.body_wp, sizeof a.body_wp) == 0, "Jolt body WorldPosition bits identical across shift_distance");
    check(a.physics_hash == b.physics_hash, "Jolt physics state_hash identical across shift_distance");
    check(std::memcmp(&a.ship_wp, &c.ship_wp, sizeof a.ship_wp) == 0 && std::memcmp(&a.body_wp, &c.body_wp, sizeof a.body_wp) == 0 && a.physics_hash == c.physics_hash,
          "WorldPosition and physics state_hash identical with 1 vs 4 workers");
}

JAGE_TEST(large_world, world_position_schema_json_and_wire_budget) {
    sc::link_builtin_components();
    const schema::Type* wp_type = schema::find_type("WorldPosition");
    check(wp_type != nullptr, "WorldPosition is registered in schema");
    check(wp_type->hash == 0x121adfe064cf5400ull, "WorldPosition TypeHash preserved");
    check(schema::layout_fingerprint(*wp_type) == 0x2fa0d6f127b61817ull, "WorldPosition LayoutHash preserved");
    const sc::WorldPosition def{};
    check(def.ecef.x == 0.0 && def.ecef.y == 0.0 && def.ecef.z == 0.0, "default WorldPosition is {0, 0, 0}");

    // JSON round-trip for legacy Geodetic, Flat zero, and 700 km positions.
    for (const schema::Vec3d& sample : {schema::Vec3d{6378137.0, 0.0, 0.0}, schema::Vec3d{0.0, 0.0, 0.0}, schema::Vec3d{700'000.123, 0.0, 700'000.456}}) {
        sc::WorldPosition in{sample, yaw_quatd(0.5)};
        const jage::core::json::Value j = schema::to_json(*wp_type, &in);
        sc::WorldPosition out{};
        std::vector<schema::Issue> issues;
        check(schema::from_json(*wp_type, j, &out, issues) && issues.empty(), "WorldPosition JSON round-trips");
        check(vec3d_dist(in.ecef, out.ecef) < 1e-9, "WorldPosition JSON preserves ecef");
    }

    // Wire budget: 0.4 m/tick steady movement at 700 km uses packed_varint (<= 8 bytes delta).
    const Program* wp_prog = replicated_program(ecs::type_id<sc::WorldPosition>());
    check(wp_prog != nullptr, "WorldPosition has a replicated program");
    sc::WorldPosition p0{{700'000.0, 0.0, 700'000.0}, {}};
    sc::WorldPosition p1{{700'000.4, 0.0, 700'000.0}, {}};
    std::vector<std::uint8_t> img0, img1;
    capture(*wp_prog, &p0, img0);
    capture(*wp_prog, &p1, img1);
    BitWriter bw;
    encode(*wp_prog, img0.data(), img1.data(), bw);
    const std::size_t delta_bytes = bw.byte_size();
    std::printf("  WorldPosition 0.4 m delta at 700 km: %zu bits (%zu bytes)\n", bw.bits(), delta_bytes);
    check(delta_bytes <= 8, "WorldPosition steady-motion delta fits in <= 8 bytes via packed_varint");

    // Ghost with both WorldPosition and Transform uses scale-only Transform program.
    const Program* scale_only = replicated_transform_scale_only_program();
    check(scale_only != nullptr && scale_only->ops.size() == 1, "scale-only Transform program has only scale");
    sc::Transform ta{{1, 2, 3}, {0, 0, 0, 1}, {1, 1, 1}};
    sc::Transform tb{{999, -500, 123}, {0, 1, 0, 0}, {1, 1, 1}};
    std::vector<std::uint8_t> ta_img, tb_img;
    capture(*scale_only, &ta, ta_img);
    capture(*scale_only, &tb, tb_img);
    BitWriter tw;
    encode(*scale_only, ta_img.data(), tb_img.data(), tw);
    check(tw.bits() == 1, "scale-only Transform sends 1 unchanged bit even when local position/rotation change");

    // Client Flat Transform derivation cost over 1,000 WorldPosition roots at 700 km.
    ecs::World dw;
    sim::Simulation dsim(dw);
    auto dorig = geo::FloatingOrigin::flat(dsim, {700'000.0, 0.0, 400'000.0}, 1000.0);
    constexpr int kGhosts = 1000;
    constexpr int kPasses = 500;
    for (int i = 0; i < kGhosts; ++i) {
        const ecs::Entity e = dw.create<sc::WorldPosition, sc::Transform>();
        dw.get<sc::WorldPosition>(e)->ecef = {700'000.0 + static_cast<double>(i) * 0.5, 0.0, 400'000.0 - static_cast<double>(i) * 0.25};
    }
    dorig->sync_transforms();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    for (int p = 0; p < kPasses; ++p) dorig->sync_transforms();
    const double ns_per_ghost = static_cast<double>(jage::platform::monotonic_ns() - t0) / static_cast<double>(kGhosts * kPasses);
    std::printf("  client Flat Transform derivation (1000 ghosts at 700 km, %d passes): %.2f ns/ghost\n", kPasses, ns_per_ghost);
    check(ns_per_ghost > 0.0, "measured client Flat Transform derivation cost");
}
