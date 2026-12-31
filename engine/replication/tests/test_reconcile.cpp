#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/replication/codec.hpp"
#include "jage/replication/sea.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#include "jage/test/alloc.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

// One field of each kind the reconcile rule compares (manual 27, "Reconciliation").
struct GridInner {
    float stepped = 0;
};
JAGE_SCHEMA_TRAITS(GridInner);
struct GridProbe {
    float stepped = 0;
    float heading = 0;
    float cycle = 0;
    float count = 0;
    std::int32_t whole = 0;
    float plain = 0;
    schema::Quat facing{};
    GridInner inner{};
    schema::Buffer<GridInner> inners{};
};
JAGE_SCHEMA_TRAITS(GridProbe);
// a bounded f32 range past where a float holds its grid
struct GridFar {
    float far = 0;
};
JAGE_SCHEMA_TRAITS(GridFar);
JAGE_STRUCT_IMPL(GridInner, 1) {
    b.internal();
    JAGE_FIELD(stepped).replicated().quantize_step(0.001);
}
JAGE_COMPONENT_IMPL(GridProbe, 1) {
    b.internal();
    JAGE_FIELD(stepped).replicated().quantize_step(0.001);
    JAGE_FIELD(heading).replicated().quantize_step(0.1).period(360);
    JAGE_FIELD(cycle).replicated().quantize_step(0.03).period(60);
    JAGE_FIELD(count).replicated().quantize_step(1);
    JAGE_FIELD(whole).replicated();
    JAGE_FIELD(plain).replicated();
    JAGE_FIELD(facing).replicated().quantize_step(0.0001);
    JAGE_FIELD(inner).replicated();
    JAGE_FIELD(inners).replicated();
}
JAGE_COMPONENT_IMPL(GridFar, 1) {
    b.internal();
    JAGE_FIELD(far).replicated().quantize_to(0.001, 0, 30000);
}

struct JageGrid {
    std::uint32_t signal = 0;
    double timer = 0;
    float speed = 0;
    schema::Buffer<GridInner> cargo{};
    float tide = 0;
};
JAGE_SCHEMA_TRAITS(JageGrid);
JAGE_COMPONENT_IMPL(JageGrid, 1) {
    b.internal();
    JAGE_FIELD(signal).predicted();
    JAGE_FIELD(timer).predicted().quantize(8, 0, 127.5);
    JAGE_FIELD(speed).predicted().quantize_step(0.001);
    JAGE_FIELD(cargo).predicted();
    JAGE_FIELD(tide).replicated().quantize_step(0.001);
}

struct JageCargo {
    std::int32_t price = 0;
    float weight = 0;
    std::int32_t cost = 0;
    std::int32_t offer = 0;
};
JAGE_SCHEMA_TRAITS(JageCargo);
JAGE_STRUCT_IMPL(JageCargo, 1) {
    b.internal();
    JAGE_FIELD(price).replicated();
    JAGE_FIELD(weight).predicted();
    JAGE_FIELD(cost).owner_only();
    JAGE_FIELD(offer).non_owner_only();
}
struct JageHold {
    schema::Buffer<GridInner> offers{};
    JageCargo load{};
    schema::Buffer<JageCargo> items{};
    std::int32_t secret = 0;
};
JAGE_SCHEMA_TRAITS(JageHold);
JAGE_COMPONENT_IMPL(JageHold, 1) {
    b.internal();
    JAGE_FIELD(offers).replicated();
    JAGE_FIELD(load).replicated();
    JAGE_FIELD(items).replicated();
    JAGE_FIELD(secret).owner_only();
}

namespace {

constexpr std::int64_t kFrame = 1'000'000'000 / 60;

void run(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

schema::Quat yaw_quat(double degrees) {
    const double h = degrees * 0.008726646259971648;
    return {0, static_cast<float>(std::sin(h)), 0, static_cast<float>(std::cos(h))};
}

LocalHostOptions sea_host(std::int64_t& now, const SeaRules& rules) {
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [rules](Session& s) { install_sea(s, rules); };
    return o;
}

// The correction log's lines while a test listens.
void keep_correction_lines(const core::Diagnostic& d, void* user) {
    if (d.subsystem == "replication" && d.message.starts_with("correction at tick")) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
}
struct CorrectionLines {
    std::vector<std::string> lines;
    void* before_user = nullptr;
    core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    CorrectionLines() { core::set_diagnostic_sink(&keep_correction_lines, &lines); }
    ~CorrectionLines() { core::set_diagnostic_sink(before, before_user); }
};

// The server world's ship of the only client.
ecs::Entity server_ship(Session& server) {
    ecs::Entity found{};
    ecs::Query q(server.world(), ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        if (v.count != 0) found = v.entities()[0];
    });
    return found;
}

// Every ghost of a client as its replicated Transform and SeaShip bytes, by ghost id.
std::map<std::int32_t, std::vector<std::uint8_t>> ghost_states(Session& client) {
    std::map<std::int32_t, std::vector<std::uint8_t>> out;
    ecs::World& w = client.world();
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            std::vector<std::uint8_t>& bytes = out[v.get_read<NetGhost>()[i].id];
            for (const std::uint64_t t : {ecs::type_id<scene::Transform>(), ecs::type_id<SeaShip>()})
                if (const void* c = w.get_read(v.entities()[i], t)) capture(*replicated_program(t), c, bytes);
        }
    });
    return out;
}

// Whether the reconcile rule takes two GridProbes as one state.
bool grid_close(const GridProbe& a, const GridProbe& b, double epsilon) {
    const Program* p = replicated_program(ecs::type_id<GridProbe>());
    if (p == nullptr) return false;
    std::vector<std::uint8_t> ia, ib;
    capture(*p, &a, ia);
    capture(*p, &b, ib);
    return close(*p, ia.data(), ib.data(), epsilon);
}

// The value a lane of GridProbe's `stepped` holds once captured onto its grid.
float on_grid_stepped(float v) {
    const Program* p = replicated_program(ecs::type_id<GridProbe>());
    GridProbe g;
    g.stepped = v;
    std::vector<std::uint8_t> image;
    if (p != nullptr) capture(*p, &g, image);
    float out = 0;
    if (image.size() >= offsetof(GridProbe, stepped) + sizeof out) std::memcpy(&out, image.data() + offsetof(GridProbe, stepped), sizeof out);
    return out;
}

// Every Warning of the replication subsystem while a test listens.
void keep_replication_warnings(const core::Diagnostic& d, void* user) {
    if (d.severity == core::Severity::Warning && d.subsystem == "replication") static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
}

}  // namespace

// The server adds 5 to the shot count of the client's ship three times, a field nothing else derives from: three corrections, each
// counted on SeaShip.shots alone, and three log lines naming it with the predicted and the confirmed count.
JAGE_TEST(reconcile, a_correction_names_the_one_field_that_diverged) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHostOptions o = sea_host(now, rules);
    o.client.correction_log = true;
    LocalHost host(o);
    run(host, now, 3);
    ClientReplication& c = *host.client(0).client();
    c.reset_correction_fields();
    const ClientStats& s = c.stats();
    const std::uint64_t corrections = s.corrections;
    const ecs::Entity ship = server_ship(host.server());
    check(host.server().world().alive(ship), "the server has the client's ship");
    std::vector<std::string> lines;
    {
        CorrectionLines listen;
        for (int k = 0; k < 3; ++k) {
            if (SeaShip* sh = host.server().world().get<SeaShip>(ship)) sh->shots += 5;
            run(host, now, 1);
        }
        lines = listen.lines;
    }
    const std::vector<CorrectionField> rows = c.correction_fields();
    std::printf("%s", correction_table_text(rows).c_str());
    for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
    check(s.corrections - corrections == 3, "three corrections");
    check(rows.size() == 1 && rows[0].type == "sea.ship" && rows[0].component == "SeaShip" && rows[0].field == "shots", "counted on SeaShip.shots alone");
    check(!rows.empty() && rows[0].first == 3 && rows[0].near_step == 0 && rows[0].max_difference == 5 && rows[0].step == 0,
          "three firsts, none near the step, a difference of 5");
    check(lines.size() == 3, "a log line per correction");
    for (const std::string& l : lines) {
        const std::size_t at = l.find("sea.ship, SeaShip.shots predicted ");
        check(at != std::string::npos && l.find("(difference 5, not quantised): a misprediction") != std::string::npos, "the line names the field and calls it a misprediction");
        if (at == std::string::npos) continue;
        char* end = nullptr;
        const unsigned long long predicted = std::strtoull(l.c_str() + at + 34, &end, 10);
        const std::size_t confirmed_at = l.find(" confirmed ", at);
        const unsigned long long confirmed = confirmed_at != std::string::npos ? std::strtoull(l.c_str() + confirmed_at + 11, nullptr, 10) : 0;
        check(confirmed == predicted + 5, "the confirmed count is the predicted one plus the server's 5");
    }
}

// Neighbouring grid points are no difference even where their floats lie a hair over the step apart; two values off the grid 1.2
// steps apart that round two points apart are near the step; and the sea at an epsilon of 1e-7 corrects no quantised field.
JAGE_TEST(reconcile, neighbouring_grid_points_are_no_correction_and_the_sea_corrects_no_quantised_field) {
    const Program* p = replicated_program(ecs::type_id<SeaShip>());
    check(p != nullptr && leaf_count(*p) == 4 && leaf_name(*p, 0) == "heading" && leaf_step(*p, 0) == 0.0001, "SeaShip's leaves in declared order");
    if (p == nullptr) return;
    SeaShip a, b;
    std::vector<std::uint8_t> ia, ib;
    FieldDifference d;
    bool hair = false, all_close = true;
    for (int k = 0; k < 1000; ++k) {
        a.heading = static_cast<float>(1.2345 + 0.0002 * k);
        b.heading = static_cast<float>(1.2346 + 0.0002 * k);
        ia.clear();
        ib.clear();
        capture(*p, &a, ia);
        capture(*p, &b, ib);
        float fa = 0, fb = 0;
        std::memcpy(&fa, ia.data() + offsetof(SeaShip, heading), sizeof fa);
        std::memcpy(&fb, ib.data() + offsetof(SeaShip, heading), sizeof fb);
        hair = hair || std::fabs(static_cast<double>(fb) - static_cast<double>(fa)) > 0.0001;
        all_close = all_close && close(*p, ia.data(), ib.data(), 1e-7) && !first_difference(*p, ia.data(), ib.data(), 1e-7, Audience::All, d);
    }
    check(hair, "the run holds neighbours whose floats lie a hair over the step apart");
    check(all_close, "every pair of neighbouring grid points is no difference");
    float grid_heading = 0;
    std::memcpy(&grid_heading, ia.data() + offsetof(SeaShip, heading), sizeof grid_heading);
    std::vector<std::uint8_t> low = ia, high = ia;
    const float below = grid_heading - 0.00006f, above = grid_heading + 0.00006f;
    std::memcpy(low.data() + offsetof(SeaShip, heading), &below, sizeof below);
    std::memcpy(high.data() + offsetof(SeaShip, heading), &above, sizeof above);
    check(first_difference(*p, low.data(), high.data(), 1e-7, Audience::All, d) && d.slot == 0 && d.near_step && d.steps > 1.1 && d.steps < 1.3,
          "two values off the grid 1.2 steps apart, two points apart: near the step");
    b.heading = a.heading + 0.0003f;
    ib.clear();
    capture(*p, &b, ib);
    check(first_difference(*p, ia.data(), ib.data(), 1e-7, Audience::All, d) && d.slot == 0 && !d.near_step, "three steps apart: a misprediction");

    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHostOptions o = sea_host(now, rules);
    o.client.correction_epsilon = 1e-7;
    LocalHost host(o);
    run(host, now, 1);
    ClientReplication& c = *host.client(0).client();
    c.reset_correction_fields();
    const std::uint64_t corrections = c.stats().corrections;
    run(host, now, 10);
    const std::vector<CorrectionField> rows = c.correction_fields();
    std::printf("%s    %llu corrections in 10 s\n", correction_table_text(rows).c_str(), static_cast<unsigned long long>(c.stats().corrections - corrections));
    std::uint64_t quantised = 0, heading = 0;
    for (const CorrectionField& f : rows) {
        if (f.step > 0) quantised += f.first;
        if (f.component == "SeaShip" && f.field == "heading") heading = f.first;
    }
    check(quantised == 0 && heading == 0, "no correction of a quantised field, none of the heading (122 within quantisation and 55 of the heading before)");
}

// A sea without pushes after its spawn: the owner's states are checked and none corrects, so the table stays empty.
JAGE_TEST(reconcile, no_correction_counts_nothing) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules));
    run(host, now, 2);
    ClientReplication& c = *host.client(0).client();
    c.reset_correction_fields();
    const ClientStats& s = c.stats();
    const std::uint64_t corrections = s.corrections, ghosts = s.corrected_ghosts, checked = s.predictions_checked;
    run(host, now, 4);
    check(s.predictions_checked - checked > 100 && s.corrections == corrections && s.corrected_ghosts == ghosts, "states checked, none corrected");
    check(c.correction_fields().empty(), "nothing counted");
}

JAGE_TEST(reconcile, a_corrected_owner_sails_from_the_servers_exact_pose_on_every_replayed_tick) {
    struct Voyage {
        struct State {
            scene::Transform pose;
            float heading, speed;
        };
        std::map<std::uint32_t, State> steps;
        std::uint32_t first_replay = 0;
    };
    for (const float distance : {69000.0f, 351154.8f}) {
        std::int64_t now = 0;
        Voyage server, owner;
        LocalHostOptions o;
        o.clients = 1;
        o.clock = [&now] { return now; };
        o.setup = [&](Session& s) {
            SeaRules rules;
            rules.push_every = 0;
            install_sea(s, rules);
            sim::System record;
            record.name = "jage.record_voyage";
            record.group = sim::Group::Predicted;
            record.order = 1;
            record.user = s.server() != nullptr ? &server : &owner;
            record.main = [](ecs::World& w, const sim::Tick&, void* user) {
                auto& log = *static_cast<Voyage*>(user);
                NetTime time;
                ecs::Query clock(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
                clock.each_chunk([&](ecs::ChunkView& v) { if (v.count != 0) time = v.get_read<NetTime>()[0]; });
                ecs::Query ships(w, ecs::QueryDesc{{ecs::type_id<SeaShip>(), ecs::type_id<scene::Transform>(), ecs::type_id<Simulated>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
                ships.each_chunk([&](ecs::ChunkView& v) {
                    if (v.count == 0) return;
                    const SeaShip& sh = v.get_read<SeaShip>()[0];
                    log.steps[time.server_tick.value] = {v.get_read<scene::Transform>()[0], sh.heading, sh.speed};
                    if (time.resimulating && !log.first_replay) log.first_replay = time.server_tick.value;
                });
            };
            (void)s.simulation().add(std::move(record));
        };
        LocalHost host(o);
        run(host, now, 3);
        ecs::World& sw = host.server().world();
        const ecs::Entity ship = server_ship(host.server());
        check(sw.alive(ship), "the owner has a ship");
        if (!sw.alive(ship)) return;
        sw.get<scene::Transform>(ship)->position = {-30000, 0, distance};
        run(host, now, 2);
        ClientReplication& c = *host.client(0).client();
        const ClientStats start = c.stats();
        c.reset_correction_fields();
        owner.first_replay = 0;
        sw.get<SeaShip>(ship)->shots += 5;
        run(host, now, 15);
        const auto rows = c.correction_fields();
        const auto snapshots = c.stats().snapshots - start.snapshots;
        const auto corrections = c.stats().corrections - start.corrections;
        check(owner.first_replay != 0 && c.stats().resimulated_ticks > start.resimulated_ticks, "the owner replayed a correction");
        check(corrections == 1 && corrections * 200 <= snapshots && rows.size() == 1 && rows[0].field == "shots", "only the forced shot count corrects");
        unsigned compared = 0, apart = 0;
        for (auto it = server.steps.lower_bound(owner.first_replay); it != server.steps.end(); ++it) {
            const auto mine = owner.steps.find(it->first);
            if (mine == owner.steps.end()) {
                ++apart;
                continue;
            }
            const auto& a = it->second;
            const auto& b = mine->second;
            ++compared;
            if (std::memcmp(&a.pose, &b.pose, sizeof a.pose) != 0 || a.heading != b.heading || a.speed != b.speed) ++apart;
        }
        std::printf("    %.0f m: %u of %u steps apart, corrections %llu in %llu snapshots\n", static_cast<double>(distance), apart, compared,
                    static_cast<unsigned long long>(corrections), static_cast<unsigned long long>(snapshots));
        check(compared > 400 && apart == 0, "pose, heading and speed agree from the first replayed tick onwards");
    }
}

JAGE_TEST(reconcile, prediction_keeps_sub_grid_changes_through_spawns_deltas_and_sparse_replay) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHostOptions o = sea_host(now, rules);
    o.clients = 2;
    LocalHost host(o);
    run(host, now, 2);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& owner = *host.client(0).client();
    ClientReplication& observer = *host.client(1).client();
    const ecs::Entity e = sw.create<NetGhost, NetOwner, JageGrid>();
    sw.get<NetGhost>(e)->mode = NetGhostMode::OwnerPredicted;
    sw.get<NetOwner>(e)->connection = owner.connection_id();
    JageGrid& start = *sw.get<JageGrid>(e);
    start.timer = 0.25;
    start.speed = -0.12355f;
    start.cargo.push_back(GridInner{4.36579f});
    start.tide = 0.12345f;
    run(host, now, 1);
    const auto id = sw.get_read<NetGhost>(e)->id;
    const ecs::Entity mine = owner.ghost_entity(id), other = observer.ghost_entity(id);
    check(owner.ghost_info(mine).predicted && host.client(1).world().alive(other) && !observer.ghost_info(other).predicted, "only the owner predicts");
    if (!cw.alive(mine) || !host.client(1).world().alive(other)) return;
    const JageGrid& spawn = *cw.get_read<JageGrid>(mine);
    check(spawn.timer == 0.25 && spawn.speed == -0.12355f && spawn.cargo.size() == 1 && spawn.cargo[0].stepped == 4.36579f, "the owner spawns with the exact predicted lanes");
    const JageGrid& remote = *host.client(1).world().get_read<JageGrid>(other);
    check(remote.timer == 0 && remote.speed == -0.124f && remote.cargo.size() == 1 && remote.cargo[0].stepped == 4.366f && spawn.tide == 0.123f,
          "observers and server fields use the grid, with ties to even");
    const NetTick initial = owner.ghost_info(mine).newest_tick, grid = observer.ghost_info(other).newest_tick;
    const auto before = owner.stats().corrections;
    sw.get<JageGrid>(e)->speed = -0.12365f;
    run(host, now, 1);
    check(owner.ghost_info(mine).newest_tick.newer_than(initial) && observer.ghost_info(other).newest_tick == grid && owner.stats().corrections == before,
          "only the owner gets the sub-grid change and the correction tolerance still holds");
    JageGrid& update = *sw.get<JageGrid>(e);
    update.timer = 0.75;
    update.cargo[0].stepped = 4.36581f;
    ++update.signal;
    run(host, now, 1);
    const NetTick changed = owner.ghost_info(mine).newest_tick;
    const JageGrid& delta = *cw.get_read<JageGrid>(mine);
    check(owner.stats().corrections == before + 1 && delta.timer == 0.75 && delta.speed == -0.12365f && delta.cargo.size() == 1 && delta.cargo[0].stepped == 4.36581f,
          "a correction takes the exact delta against the acknowledged owner image");
    check(host.client(1).world().get_read<JageGrid>(other)->timer == 1, "the observer's delta rounds the other tie up");
    const ecs::Entity trigger = sw.create<NetGhost, JageGrid>();
    sw.get<NetGhost>(trigger)->mode = NetGhostMode::Predicted;
    run(host, now, 1);
    const auto replay = owner.stats().resimulated_ticks;
    sw.get<JageGrid>(trigger)->signal = 3;
    sw.get<JageGrid>(trigger)->timer = 3.125;
    run(host, now, 1);
    const auto both = sw.get_read<NetGhost>(trigger)->id;
    const auto* a = cw.get_read<JageGrid>(owner.ghost_entity(both));
    const auto* b = host.client(1).world().get_read<JageGrid>(observer.ghost_entity(both));
    check(a && b && a->timer == 3.125 && b->timer == 3.125, "all predictors of an unowned predicted ghost receive the exact value");
    const JageGrid& restored = *cw.get_read<JageGrid>(mine);
    check(owner.stats().resimulated_ticks > replay && owner.ghost_info(mine).newest_tick == changed && restored.timer == 0.75 && restored.speed == -0.12365f &&
              restored.cargo.size() == 1 && restored.cargo[0].stepped == 4.36581f, "another ghost's correction restores exact lanes from local history between updates");
}

JAGE_TEST(reconcile, a_server_counter_arrives_without_rolling_back_the_owners_heading) {
    for (const bool late : {false, true}) {
        std::int64_t now = 0;
        SeaRules rules;
        rules.push_every = 0;
        if (late) rules.stop_at = 30;
        LocalHostOptions o = sea_host(now, rules);
        if (late) o.client.max_resimulation = 0;
        LocalHost host(o);
        Session& server = host.server();
        Session& client = host.client(0);
        ClientReplication& c = *client.client();
        run(host, now, 4);
        const ecs::Entity ship = server_ship(server);
        const ecs::Entity mine = c.ghost_entity(server.server()->ghost_info(ship).id);
        check(c.ghost_info(mine).predicted && c.ghost_info(mine).mode == NetGhostMode::OwnerPredicted, "the owner predicts the ship");
        if (!server.world().alive(ship) || !client.world().alive(mine)) return;
        const float heading = client.world().get_read<SeaShip>(mine)->heading;
        const ClientStats start = c.stats();
        const auto owner_writes = client.world().writes(ecs::type_id<NetOwner>());
        c.reset_correction_fields();
        std::uint32_t arrived = 0;
        bool current = true;
        for (int frame = 0; frame < 240; ++frame) {
            server.world().get<SeaShip>(ship)->pushes = server.server()->tick().value + 1;
            now += kFrame;
            host.update(now);
            const GhostInfo g = c.ghost_info(mine);
            const auto count = client.world().get_read<SeaShip>(mine)->pushes;
            if (count != 0 && count != arrived) {
                current = current && count == g.newest_tick.value;
                arrived = count;
            }
        }
        const ClientStats& s = c.stats();
        std::printf("    %s: %llu checks, %llu corrections, %llu replay ticks, counter %u\n", late ? "past replay" : "moving",
                    static_cast<unsigned long long>(s.predictions_checked - start.predictions_checked), static_cast<unsigned long long>(s.corrections - start.corrections),
                    static_cast<unsigned long long>(s.resimulated_ticks - start.resimulated_ticks), arrived);
        check(late || client.world().get_read<SeaShip>(mine)->heading != heading, "the owner simulates the heading");
        check(client.world().writes(ecs::type_id<NetOwner>()) == owner_writes, "an unchanged server component stays clean");
        check(current && arrived == c.ghost_info(mine).newest_tick.value && s.predictions_checked - start.predictions_checked > 100, "the newest server count arrives");
        check(s.corrections == start.corrections && s.resimulated_ticks == start.resimulated_ticks && c.correction_fields().empty(), "a server counter never corrects");
    }
}

JAGE_TEST(reconcile, hidden_nested_changes_send_no_delta) {
    const Program* p = replicated_program(ecs::type_id<JageHold>());
    check(p != nullptr, "hold program");
    if (p == nullptr) return;
    JageHold h;
    h.items.push_back(JageCargo{});
    std::vector<std::uint8_t> base, changed;
    capture(*p, &h, base);
    h.load.cost = 17;
    h.items[0].cost = 23;
    capture(*p, &h, changed);
    BitWriter same, other, owner;
    encode(*p, base.data(), base.data(), same, nullptr, Audience::Other);
    encode(*p, base.data(), changed.data(), other, nullptr, Audience::Other);
    encode(*p, base.data(), changed.data(), owner, nullptr, Audience::Owner);
    check(other.bits() == same.bits() && owner.bits() > same.bits(), "only the owner gets the nested changes");
    FieldDifference d;
    check(!first_difference(*p, base.data(), changed.data(), 0, Audience::Other, d), "hidden changes do not reconcile");
}

JAGE_TEST(reconcile, nested_fields_keep_their_audience_on_spawn_and_update) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHostOptions o = sea_host(now, rules);
    o.clients = 2;
    LocalHost host(o);
    run(host, now, 2);
    ecs::World& sw = host.server().world();
    const ecs::Entity e = sw.create<NetGhost, NetOwner, JageHold>();
    sw.get<NetGhost>(e)->mode = NetGhostMode::Predicted;
    sw.get<NetOwner>(e)->connection = host.client(0).client()->connection_id();
    sw.get<JageHold>(e)->items.push_back(JageCargo{});
    for (int step = 1; step <= 2; ++step) {
        JageHold& h = *sw.get<JageHold>(e);
        h.load = JageCargo{step, 0, 10 + step, 20 + step};
        h.items[0] = JageCargo{step, 0, 30 + step, 40 + step};
        run(host, now, 3);
        for (std::uint32_t i = 0; i < 2; ++i) {
            auto& peer = host.client(i);
            const auto copy = peer.client()->ghost_entity(sw.get_read<NetGhost>(e)->id);
            check(peer.world().alive(copy), "both clients have the hold");
            if (!peer.world().alive(copy)) return;
            JageHold& got = *peer.world().get<JageHold>(copy);
            const int local = step == 1 ? 0 : 77;
            check(got.load.price == step && got.load.cost == (i == 0 ? 10 + step : local) && got.load.offer == (i == 0 ? local : 20 + step), "struct audience");
            check(got.items.size() == 1 && got.items[0].price == step && got.items[0].cost == (i == 0 ? 30 + step : local) &&
                      got.items[0].offer == (i == 0 ? local : 40 + step), "buffer audience");
            if (got.items.empty()) return;
            if (i == 0) got.load.offer = got.items[0].offer = 77;
            else got.load.cost = got.items[0].cost = 77;
        }
    }
}

JAGE_TEST(reconcile, a_predicted_ghost_merges_the_visible_server_fields_and_attributes_only_predicted_drift) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules));
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& c = *host.client(0).client();
    const ecs::Entity e = sw.create<NetGhost, JageHold>();
    sw.get<NetGhost>(e)->mode = NetGhostMode::Predicted;
    sw.get<JageHold>(e)->items.push_back(JageCargo{});
    run(host, now, 3);
    const ecs::Entity copy = c.ghost_entity(sw.get_read<NetGhost>(e)->id);
    check(c.ghost_info(copy).predicted, "a predicted ghost without an owner");
    if (!cw.alive(copy)) return;
    cw.get<JageHold>(copy)->secret = 42;
    c.reset_correction_fields();
    const auto corrections = c.stats().corrections;
    JageHold& h = *sw.get<JageHold>(e);
    h.offers.push_back(GridInner{2});
    h.load.price = 3;
    h.items[0].price = 4;
    h.secret = 5;
    run(host, now, 1);
    const JageHold& got = *cw.get_read<JageHold>(copy);
    check(got.offers.size() == 1 && got.offers[0].stepped == 2 && got.load.price == 3 && got.items.size() == 1 && got.items[0].price == 4,
          "server buffer growth and server fields of a struct and a buffer element arrive");
    check(got.secret == 42 && c.stats().corrections == corrections, "the owner-only field stays local and no prediction differs");
    JageHold& changed = *sw.get<JageHold>(e);
    changed.offers.clear();
    changed.items[0] = JageCargo{6, 8};
    run(host, now, 1);
    const auto rows = c.correction_fields();
    check(rows.size() == 1 && rows[0].field == "items[].weight" && rows[0].first == 1, "only the predicted weight corrects, at its full leaf index");
    const JageHold& corrected = *cw.get_read<JageHold>(copy);
    check(corrected.offers.empty() && corrected.items[0].price == 6 && corrected.items[0].weight == 8 && corrected.secret == 42, "a correction takes the visible state");
}

JAGE_TEST(reconcile, a_replay_from_a_tick_without_a_new_cargo_state_keeps_the_last_server_price) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHost host(sea_host(now, rules));
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    ClientReplication& c = *host.client(0).client();
    const ecs::Entity e = sw.create<NetGhost, JageHold>();
    sw.get<NetGhost>(e)->mode = NetGhostMode::Predicted;
    run(host, now, 3);
    const ecs::Entity copy = c.ghost_entity(sw.get_read<NetGhost>(e)->id);
    const ecs::Entity ship = server_ship(host.server());
    check(c.ghost_info(copy).predicted && sw.alive(ship), "both ghosts predict");
    if (!cw.alive(copy) || !sw.alive(ship)) return;
    const auto corrections = c.stats().corrections;
    sw.get<JageHold>(e)->load.price = 17;
    const NetTick price_tick{host.server().server()->tick().value + 1};
    for (int f = 0; f < 4 && host.server().server()->tick() != price_tick; ++f) {
        now += kFrame;
        host.update(now);
    }
    sw.get<SeaShip>(ship)->shots += 5;
    run(host, now, 1);
    check(c.ghost_info(copy).newest_tick == price_tick, "no cargo update at the ship's correction tick");
    check(c.stats().corrections == corrections + 1 && cw.get_read<JageHold>(copy)->load.price == 17, "only the ship corrects and its replay keeps the new price");
}

// The attribution of 1000 corrections, a field and a whole ghost's cause in turn, into a type's table: no allocation.
JAGE_TEST(reconcile, attributing_a_thousand_corrections_allocates_nothing) {
    detail::GhostTypes types;
    std::vector<std::uint64_t> components = {ecs::type_id<scene::Transform>(), ecs::type_id<SeaShip>()};
    std::sort(components.begin(), components.end());
    detail::GhostType* t = types.add(1, "attribution", {}, GhostConfig{}, components, false);
    const bool ship_first = components[0] == ecs::type_id<SeaShip>();
    scene::Transform tr;
    SeaShip a, b;
    b.speed = 4;
    const void* pa[2] = {ship_first ? static_cast<const void*>(&a) : &tr, ship_first ? static_cast<const void*>(&tr) : &a};
    const void* pb[2] = {ship_first ? static_cast<const void*>(&b) : &tr, ship_first ? static_cast<const void*>(&tr) : &b};
    std::vector<std::uint8_t> ia, ib;
    detail::capture_ghost(*t, std::span<const void* const>(pa, 2), ia);
    detail::capture_ghost(*t, std::span<const void* const>(pb, 2), ib);
    detail::GhostDifference d;
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int i = 0; i < 1000; ++i) {
        if (i % 2 == 0) (void)detail::ghost_first_difference(*t, ia.data(), ib.data(), 0.01, Audience::Owner, d);
        else d.cause = detail::CorrectionCause::NoRecord;
        detail::count_correction(*t, d);
    }
    jage::test_alloc::watch = false;
    const std::uint64_t allocations = jage::test_alloc::count.load();
    std::uint64_t counted = 0;
    for (const detail::CorrectionCount& k : t->corrections) counted += k.first;
    std::printf("    %llu allocations over 1000 attributions\n", static_cast<unsigned long long>(allocations));
    check(counted == 1000 && t->corrections[0].first == 500, "every attribution counted, half of them the missing record");
    check(!jage::test_alloc::counts() || allocations == 0, "attributing allocates nothing");
}

// A ghost close refuses with no field named (a component past 64 buffers) has its own row, so the first column sums to the corrections.
JAGE_TEST(reconcile, a_correction_without_a_named_field_has_its_row) {
    detail::GhostTypes types;
    detail::GhostType* t = types.add(1, "unnamed", {}, GhostConfig{}, {ecs::type_id<SeaShip>()}, false);
    detail::GhostDifference d;
    check(d.cause == detail::CorrectionCause::None, "no difference found is the cause None");
    detail::count_correction(*t, d);
    std::string component, field;
    double step = 0;
    const std::uint32_t slot = detail::correction_slot(*t, d);
    check(slot < t->corrections.size() && t->corrections[slot].first == 1, "counted in a slot of the table");
    check(detail::correction_slot_name(*t, slot, component, field, step) && component.empty() && field == "(beyond the counted buffers)", "the row names it");
}

// The same sea with pushes run twice, once with every correction logged: the same corrections and the same ghost states, bit for bit.
JAGE_TEST(reconcile, the_correction_log_leaves_the_simulation_as_it_is) {
    std::map<std::int32_t, std::vector<std::uint8_t>> states[2];
    std::uint64_t corrections[2] = {}, replayed[2] = {}, lines = 0, dropped = 0, ghosts = 0;
    for (int logged = 0; logged < 2; ++logged) {
        std::int64_t now = 0;
        SeaRules rules;
        rules.push_every = 10;
        rules.npcs = 4;
        LocalHostOptions o = sea_host(now, rules);
        o.client.correction_log = logged == 1;
        o.client.correction_log_per_second = 1;
        LocalHost host(o);
        net::SimProfile way;
        way.latency_ms = 40;
        (void)host.set_profile(0, way, way);
        CorrectionLines listen;
        run(host, now, 8);
        const ClientStats& s = host.client(0).client()->stats();
        states[logged] = ghost_states(host.client(0));
        corrections[logged] = s.corrections;
        replayed[logged] = s.resimulated_ticks;
        if (logged == 1) {
            lines = listen.lines.size();
            dropped = s.correction_lines_dropped;
            ghosts = s.corrected_ghosts;
            check(s.correction_lines == lines, "every line told is counted");
        }
    }
    std::printf("    %llu corrections, %llu ticks replayed; logged: %llu lines, %llu left out by the rate\n", static_cast<unsigned long long>(corrections[1]),
                static_cast<unsigned long long>(replayed[1]), static_cast<unsigned long long>(lines), static_cast<unsigned long long>(dropped));
    check(corrections[0] > 8 && corrections[0] == corrections[1] && replayed[0] == replayed[1], "the same corrections and replays");
    check(!states[0].empty() && states[0] == states[1], "the same ghost states bit for bit");
    check(lines + dropped == ghosts && lines <= 9 && dropped > 0, "one line a second at most, the rest counted");
}
// A character facing south: its yaw a hair either side of the half turn and the rotation it writes, whose sign flips there.
JAGE_TEST(reconcile, a_yaw_and_a_rotation_either_side_of_the_half_turn_are_no_difference) {
    const Program* tp = replicated_program(ecs::type_id<scene::Transform>());
    const Program* mp = replicated_program(ecs::type_id<physics::CharacterMotor>());
    check(tp != nullptr && mp != nullptr, "Transform and CharacterMotor replicate");
    if (tp == nullptr || mp == nullptr) return;
    std::vector<std::uint8_t> a, b;
    scene::Transform ta, tb;
    ta.rotation = yaw_quat(179.9999);
    tb.rotation = yaw_quat(-179.9999);
    capture(*tp, &ta, a);
    capture(*tp, &tb, b);
    check(close(*tp, a.data(), b.data(), 0.01), "q and -q of one facing are no correction");
    tb.rotation = yaw_quat(-178.0);
    b.clear();
    capture(*tp, &tb, b);
    check(!close(*tp, a.data(), b.data(), 0.01), "two facings two degrees apart are a difference");
    physics::CharacterMotor ma, mb;
    ma.yaw = 179.9995f;
    mb.yaw = -179.9998f;
    a.clear();
    b.clear();
    capture(*mp, &ma, a);
    capture(*mp, &mb, b);
    check(close(*mp, a.data(), b.data(), 0.01), "a yaw of 179.9995 and one of -179.9998 degrees are 0.0007 apart");
    mb.yaw = -179.0f;
    b.clear();
    capture(*mp, &mb, b);
    check(!close(*mp, a.data(), b.data(), 0.01), "179.9995 and -179 are a degree apart");
}

// A client whose prediction history is shorter than its replay window, at 400 ms round trip: its states older than the history are
// still compared, so only the spawn corrects, not every snapshot.
JAGE_TEST(reconcile, a_short_prediction_history_still_holds_every_tick_a_replay_starts_from) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    LocalHostOptions o = sea_host(now, rules);
    o.client.prediction_history = 4;
    LocalHost host(o);
    net::SimProfile way;
    way.latency_ms = 200;
    (void)host.set_profile(0, way, way);
    run(host, now, 4);
    const ClientStats& s = host.client(0).client()->stats();
    const std::uint64_t settled = s.corrections, checked = s.predictions_checked;
    run(host, now, 6);
    std::printf("    %llu corrections in 6 s over %llu states checked, %llu ticks replayed\n", static_cast<unsigned long long>(s.corrections - settled),
                static_cast<unsigned long long>(s.predictions_checked - checked), static_cast<unsigned long long>(s.resimulated_ticks));
    check(s.predictions_checked - checked > 100, "the owner's states keep being checked");
    check(s.corrections - settled == 0, "and none corrects without a difference");
}

// At a 2.4 s round trip every state is older than any replay: the server's pushes reach the client all the same, and at rest the
// client's ship stands where the server's does.
JAGE_TEST(reconcile, a_state_older_than_any_replay_is_taken_as_it_is) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 30;
    rules.stop_at = 30 * 10;
    LocalHost host(sea_host(now, rules));
    net::SimProfile way;
    way.latency_ms = 1200;
    (void)host.set_profile(0, way, way);
    run(host, now, 25);
    const ClientStats& s = host.client(0).client()->stats();
    std::string why;
    const bool same = sea_matches(host.server(), host.client(0), why);
    if (!same) std::printf("    %s\n", why.c_str());
    std::printf("    %llu corrections, %llu ticks replayed, lead %.1f ticks\n", static_cast<unsigned long long>(s.corrections), static_cast<unsigned long long>(s.resimulated_ticks), s.lead_ticks);
    check(s.corrections > 0, "the pushes are corrected");
    check(same, "at rest the client holds the server's state");
}

// A full history of 128 sixteen-byte inputs: a thousand ticks added at the newest end, fifty late ones in between, and lookups.
JAGE_TEST(reconcile, a_full_input_history_adds_and_reads_without_allocating) {
    InputHistory h(ecs::type_id<SeaHelm>(), 128);
    std::vector<std::uint8_t> value(16, 0);
    for (std::uint32_t t = 1; t <= 128; t += 2) h.add(NetTick{t}, value);
    for (std::uint32_t t = 129; t <= 192; ++t) h.add(NetTick{t}, value);
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    std::uint32_t found = 0;
    for (std::uint32_t t = 193; t < 1193; ++t) {
        value[0] = static_cast<std::uint8_t>(t);
        h.add(NetTick{t}, value);
        if (t % 20 == 0) h.add(NetTick{t - 3}, value);
        const InputEntry* e = h.at(NetTick{t - 5});
        found += e != nullptr && e->tick == NetTick{t - 5} ? 1u : 0u;
    }
    jage::test_alloc::watch = false;
    const std::uint64_t allocations = jage::test_alloc::count.load();
    bool ascending = h.size() == 128;
    for (std::size_t i = 1; i < h.size(); ++i) ascending = ascending && h[i].tick.newer_than(h[i - 1].tick);
    std::printf("    %llu allocations over 1050 adds and 1000 lookups\n", static_cast<unsigned long long>(allocations));
    check(ascending && h.newest() == NetTick{1192} && h[0].tick == NetTick{1065} && h[127].value[0] == static_cast<std::uint8_t>(1192), "128 entries, oldest first");
    check(found == 1000, "every lookup finds its tick");
    check(!jage::test_alloc::counts() || allocations == 0, "a full history adds and reads without allocating");
}

// A replay limit beyond any history (UINT32_MAX) with no prediction history of its own: the limit is bounded at 1024 ticks and the
// history holds the replay window, so the client still replays the server's shoves instead of keeping a ring of no slots.
JAGE_TEST(reconcile, an_unbounded_replay_limit_keeps_a_history_and_replays) {
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 30;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.client.prediction_history = 0;
    o.client.max_resimulation = std::numeric_limits<std::uint32_t>::max();
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    net::SimProfile way;
    way.latency_ms = 50;
    (void)host.set_profile(0, way, way);
    for (int f = 0; f < 600; ++f) {
        now += 1'000'000'000 / 60;
        host.update(now);
    }
    const ClientStats& st = host.client(0).client()->stats();
    std::printf("    %llu corrections, %llu ticks replayed\n", static_cast<unsigned long long>(st.corrections), static_cast<unsigned long long>(st.resimulated_ticks));
    check(st.corrections > 0 && st.resimulated_ticks > 0, "the shoves are corrected by replays");
}

JAGE_TEST(reconcile, a_playback_without_a_command_allocates_nothing) {
    ecs::World w;
    (void)w.commands().create();
    w.playback();
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int i = 0; i < 100; ++i) w.playback();
    jage::test_alloc::watch = false;
    check(!jage::test_alloc::counts() || jage::test_alloc::count.load() == 0, "a hundred playbacks of nothing allocate nothing");
}

JAGE_TEST(reconcile, a_world_without_a_climber_pays_nothing_for_climbing) {
    ecs::World w;
    (void)w.create<scene::Transform, physics::CharacterMotor>();
    jage::test_alloc::count = 0;
    jage::test_alloc::watch = true;
    for (int i = 0; i < 100; ++i) {
        animation::traversal_before_tick(w);
        animation::traversal_after_tick(w);
    }
    jage::test_alloc::watch = false;
    std::printf("    %llu allocations in a hundred steps\n", static_cast<unsigned long long>(jage::test_alloc::count.load()));
    check(!jage::test_alloc::counts() || jage::test_alloc::count.load() == 0, "a hundred steps without a climber allocate nothing");
}

#if defined(__APPLE__)
constexpr double kSteadyClientStepAllocations = 69;  // the step and the two frames drawn at their own time
#endif

// The whole client session step of a steady sea (simulation, transforms, physics, the simulated link and replication) on macOS with the
// job pool stopped: no more allocations than measured. Elsewhere, and in builds without the counting hook, it prints the number.
JAGE_TEST(reconcile, a_steady_client_session_step_allocates_at_most_its_measured_count) {
    const bool pool = jage::jobs::started();
    if (pool) jage::jobs::stop();
    std::int64_t now = 0;
    SeaRules rules;
    rules.push_every = 0;
    rules.npcs = 12;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "none";
    o.clock = [&now] { return now; };
    o.setup = [&](Session& s) { install_sea(s, rules); };
    LocalHost host(o);
    Session& client = host.client(0);
    for (int f = 0; f < 600; ++f) {
        now += 1'000'000'000 / 60;
        host.update(now);
    }
    const std::uint64_t steps0 = client.simulation().stats().steps, corrections0 = client.client()->stats().corrections;
    std::uint64_t total = 0;
    for (int f = 0; f < 600; ++f) {
        now += 1'000'000'000 / 60;
        jage::test_alloc::count = 0;
        jage::test_alloc::watch = true;
        client.update(now);
        jage::test_alloc::watch = false;
        total += jage::test_alloc::count.load();
        host.server().update(now);
    }
    const std::uint64_t steps = client.simulation().stats().steps - steps0;
    const double per_step = steps != 0 ? static_cast<double>(total) / static_cast<double>(steps) : 0;
    std::printf("    %llu allocations over %llu client steps and 600 frames: %.2f per step, %llu corrections\n", static_cast<unsigned long long>(total),
                static_cast<unsigned long long>(steps), per_step, static_cast<unsigned long long>(client.client()->stats().corrections - corrections0));
    check(steps > 250 && client.client()->stats().corrections == corrections0, "a steady run: the client steps and corrects nothing");
#if defined(__APPLE__)
    if (jage::test_alloc::counts()) check(per_step <= kSteadyClientStepAllocations, "no more allocations per step than measured");
#endif
    if (pool) jage::jobs::start();
}

// Helm stopped, the server walks its ship's heading a grid point a tick: the client falls behind and corrects; a heading jittering
// between two neighbouring grid points at an epsilon below the step never does.
JAGE_TEST(reconcile, a_heading_walking_one_step_a_tick_corrects_and_one_jittering_between_neighbours_does_not) {
    // two neighbouring grid points of the heading whose floats lie a hair over the step apart
    const Program* p = replicated_program(ecs::type_id<SeaShip>());
    if (p == nullptr) return;
    float lo = 0, hi = 0;
    for (int k = 0; k < 10000 && !(static_cast<double>(hi) - static_cast<double>(lo) > 0.0001); ++k) {
        SeaShip a, b;
        a.heading = static_cast<float>(1.0 + 0.0001 * k);
        b.heading = static_cast<float>(1.0 + 0.0001 * (k + 1));
        std::vector<std::uint8_t> ia, ib;
        capture(*p, &a, ia);
        capture(*p, &b, ib);
        std::memcpy(&lo, ia.data() + offsetof(SeaShip, heading), sizeof lo);
        std::memcpy(&hi, ib.data() + offsetof(SeaShip, heading), sizeof hi);
    }
    check(static_cast<double>(hi) - static_cast<double>(lo) > 0.0001, "two neighbours a hair over the step apart");
    for (const bool walk : {false, true}) {
        std::int64_t now = 0;
        SeaRules rules;
        rules.push_every = 0;
        rules.stop_at = 60;
        LocalHostOptions o = sea_host(now, rules);
        o.client.correction_epsilon = 1e-7;
        LocalHost host(o);
        run(host, now, 2);
        const ecs::Entity ship = server_ship(host.server());
        check(host.server().world().alive(ship), "the server has the client's ship");
        SeaShip* sh = host.server().world().get<SeaShip>(ship);
        if (sh == nullptr) return;
        sh->speed = 0;
        sh->heading = lo;
        run(host, now, 3);
        ClientReplication& c = *host.client(0).client();
        c.reset_correction_fields();
        const std::uint64_t corrections = c.stats().corrections;
        for (int tick = 0; tick < 300; ++tick) {
            if (SeaShip* s = host.server().world().get<SeaShip>(ship)) s->heading = walk ? static_cast<float>(static_cast<double>(lo) + 0.0001 * (tick + 1)) : ((tick / 7) % 2 == 0 ? hi : lo);
            now += kFrame;
            host.update(now);
        }
        const std::uint64_t taken = c.stats().corrections - corrections;
        std::uint64_t heading = 0;
        double largest = 0;
        for (const CorrectionField& f : c.correction_fields())
            if (f.component == "SeaShip" && f.field == "heading") heading = f.first, largest = f.max_difference;
        std::printf("    %s: %llu corrections in 5 s, %llu on the heading, largest %.6f\n", walk ? "walk" : "jitter", static_cast<unsigned long long>(taken),
                    static_cast<unsigned long long>(heading), largest);
        if (walk) check(heading > 10 && largest >= 0.0002, "a walk of one step a tick corrects on the heading, at two steps or more");
        else check(heading == 0, "a jitter between neighbouring grid points is no correction");
    }
}

// GridProbe's fields: neighbours equal, two points corrected; a whole-number period's seam, an epsilon above the step, a count in a
// float and in an integer, an unquantised float, a nested struct and a buffer element.
JAGE_TEST(reconcile, the_grid_rule_on_each_kind_of_field) {
    GridProbe a, b;
    bool hair = false, neighbours = true, two_apart = false;
    for (int k = 0; k < 2000; ++k) {
        a.stepped = static_cast<float>(1.0 + 0.001 * k);
        b.stepped = static_cast<float>(1.0 + 0.001 * (k + 1));
        hair = hair || std::fabs(static_cast<double>(on_grid_stepped(b.stepped)) - static_cast<double>(on_grid_stepped(a.stepped))) > 0.001;
        neighbours = neighbours && grid_close(a, b, 1e-7);
        b.stepped = static_cast<float>(1.0 + 0.001 * (k + 2));
        two_apart = two_apart || grid_close(a, b, 1e-7);
    }
    check(hair && neighbours && !two_apart, "neighbours a hair over the step apart are equal, two grid points apart never");
    a = GridProbe{};
    b = GridProbe{};
    a.heading = 359.9f;
    b.heading = 0.0f;
    check(grid_close(a, b, 1e-7), "359.9 and 0 are neighbours across the seam of a period of 360 at 0.1");
    a.heading = 359.8f;
    check(!grid_close(a, b, 1e-7), "359.8 and 0 are two points apart");
    a.heading = 0;
    a.cycle = 59.97f;
    check(grid_close(a, b, 1e-7), "59.97 and 0 are neighbours across a period of 60 at 0.03, 2000 points that come out a hair above 2000");
    a.cycle = 59.94f;
    check(!grid_close(a, b, 1e-7), "59.94 and 0 are two points apart");
    a.cycle = 0;
    a = GridProbe{};
    b = GridProbe{};
    a.stepped = 2.0f;
    b.stepped = 2.002f;
    check(!grid_close(a, b, 0.0015), "an epsilon of 0.0015 over a step of 0.001: a gap of 0.002 corrects");
    b.stepped = 2.001f;
    check(grid_close(a, b, 0.0015), "a gap of 0.001 does not");
    b.stepped = 2.0f;
    a.count = 2;
    b.count = 3;
    check(grid_close(a, b, 1e-7), "a float of step 1 at 2 and 3 is equal, as it was");
    a.count = b.count = 0;
    a.whole = 2;
    b.whole = 3;
    check(!grid_close(a, b, 0.01), "an integer at 2 and 3 corrects");
    a.whole = b.whole = 0;
    a.plain = 1.0f;
    b.plain = 1.009f;
    check(grid_close(a, b, 0.01), "an unquantised float within the epsilon is equal");
    b.plain = 1.011f;
    check(!grid_close(a, b, 0.01), "and beyond it corrects");
    b.plain = 1.0f;
    bool nested = true, buffered = true, nested_two = false, buffered_two = false;
    for (int k = 0; k < 500; ++k) {
        a.inners.clear();
        b.inners.clear();
        a.inner.stepped = static_cast<float>(1.0 + 0.001 * k);
        b.inner.stepped = static_cast<float>(1.0 + 0.001 * (k + 1));
        nested = nested && grid_close(a, b, 1e-7);
        b.inner.stepped = static_cast<float>(1.0 + 0.001 * (k + 2));
        nested_two = nested_two || grid_close(a, b, 1e-7);
        b.inner = a.inner;
        a.inners.clear();
        b.inners.clear();
        a.inners.push_back(GridInner{static_cast<float>(1.0 + 0.001 * k)});
        b.inners.push_back(GridInner{static_cast<float>(1.0 + 0.001 * (k + 1))});
        buffered = buffered && grid_close(a, b, 1e-7);
        b.inners.clear();
        b.inners.push_back(GridInner{static_cast<float>(1.0 + 0.001 * (k + 2))});
        buffered_two = buffered_two || grid_close(a, b, 1e-7);
    }
    check(nested && !nested_two, "a nested struct's quantised field takes the rule");
    check(buffered && !buffered_two, "a buffer element's quantised field takes the rule");
}

// A rotation's lanes one grid point off, as itself or its negation, are equal; two points off they correct.
JAGE_TEST(reconcile, rotation_neighbours_as_q_and_as_minus_q_are_no_correction) {
    GridProbe a, b;
    bool same = true, flipped = true, two = false;
    const auto point = [](double v, int off) { return static_cast<float>((std::nearbyint(v * 10000) + off) * 0.0001); };
    for (int k = 0; k < 400; ++k) {
        const schema::Quat q = yaw_quat(0.37 * k);
        const double y = static_cast<double>(q.y), w = static_cast<double>(q.w);
        a.facing = {0, point(y, 0), 0, point(w, 0)};
        b.facing = {0, point(y, 1), 0, point(w, -1)};
        same = same && grid_close(a, b, 1e-7);
        b.facing = {0, -point(y, 1), 0, -point(w, -1)};
        flipped = flipped && grid_close(a, b, 1e-7);
        b.facing = {0, point(y, 2), 0, point(w, 0)};
        two = two || grid_close(a, b, 1e-7);
    }
    check(same && flipped && !two, "one point off as q and as -q equal, two points off a correction");
}

// Where the float cannot hold the grid (an f32 past 16,384 at a step of 0.001) neighbours read up to three points apart and are
// equal; below it one point is the bound; a bounded range that reaches there is reported once.
JAGE_TEST(reconcile, a_float_past_its_grid_takes_the_neighbours_its_spacing_allows) {
    GridProbe a, b;
    a.stepped = 10000.0f;
    b.stepped = 10000.001f;
    check(grid_close(a, b, 1e-7), "at 1e4 neighbours are equal");
    b.stepped = 10000.002f;
    check(!grid_close(a, b, 1e-7), "at 1e4 two points apart correct");
    a.stepped = 20000.0f;
    b.stepped = std::nextafter(20000.0f, 3e4f);
    check(grid_close(a, b, 1e-7), "at 2e4 the next float, two grid points on, is equal");
    b.stepped = std::nextafter(std::nextafter(std::nextafter(20000.0f, 3e4f), 3e4f), 3e4f);
    check(!grid_close(a, b, 1e-7), "three floats on, six grid points, corrects");
    std::vector<std::string> warnings;
    void* before_user = nullptr;
    const core::DiagnosticSink before = core::diagnostic_sink(&before_user);
    core::set_diagnostic_sink(&keep_replication_warnings, &warnings);
    const Program* far = replicated_program(ecs::type_id<GridFar>());
    const Program* again = full_program(ecs::type_id<GridFar>());
    core::set_diagnostic_sink(before, before_user);
    check(far != nullptr && again != nullptr, "GridFar replicates");
    check(warnings.size() == 1 && warnings[0].starts_with("GridFar.far: its range reaches 30000") && warnings[0].find("up to 3 grid points apart") != std::string::npos,
          "the bounded range past its float's grid is reported once");
}
