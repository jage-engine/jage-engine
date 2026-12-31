#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/geo/geo.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/run.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace g = jage::core::geo;
namespace geo = jage::geo;
namespace sim = jage::sim;
using jage::core::Vec3d;

// a ship of the tests: constant speed and heading over ground
struct GeoTestShip {
    double speed = 0;
    double heading = 0;
};
JAGE_COMPONENT(GeoTestShip, 1) { b.internal(); JAGE_FIELD(speed); JAGE_FIELD(heading); }

namespace {

double dist(const Vec3d& a, const Vec3d& b) { return g::length(g::sub(a, b)); }
Vec3d widen(const jage::schema::Vec3& v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }

void move_ships(e::World&, e::ChunkView& v, const sim::Tick& t, void*) {
    const auto ship = v.get_read<GeoTestShip>();
    auto pos = v.get<geo::WorldPosition>();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        double s = 0, c = 0;
        g::sincosd(ship[i].heading, s, c);
        const double d = ship[i].speed * t.dt;
        pos[i].ecef = g::from_enu(g::enu_frame_at(pos[i].ecef), Vec3d{s * d, c * d, 0});
    }
}

// a world of ships on a 100 Hz clock with or without a floating origin
struct Fleet {
    e::World w;
    std::unique_ptr<sim::Simulation> sim;
    std::unique_ptr<e::Query> ships;
    std::unique_ptr<geo::FloatingOrigin> origin;
    std::vector<e::Entity> ids;
    explicit Fleet(int count, double speed = 8, bool with_origin = true, double shift = 1000) {
        jage::scene::link_builtin_components();
        sim = std::make_unique<sim::Simulation>(w, 100);
        for (int i = 0; i < count; ++i) {
            const g::GeodesicDirect at = g::geodesic_direct(54.5, 10.5, 37.0 * i, 3000.0 * i);
            const e::Entity s = w.create<geo::WorldPosition, jage::scene::Transform, GeoTestShip>();
            *w.get<geo::WorldPosition>(s) = geo::from_geodetic({at.lat2, at.lon2, 0}, 23.0 * i);
            *w.get<GeoTestShip>(s) = GeoTestShip{speed + i, 23.0 * i};
            ids.push_back(s);
        }
        add_motion();
        if (with_origin) {
            origin = std::make_unique<geo::FloatingOrigin>(*sim, w.get_read<geo::WorldPosition>(ids[0])->ecef, shift);
            origin->set_focus(ids[0]);
            origin->sync_transforms();
        }
    }
    void add_motion() {
        ships = std::make_unique<e::Query>(w, e::QueryDesc{{e::type_id<GeoTestShip>(), e::type_id<geo::WorldPosition>()}, {}, {}, {}, false});
        sim::System motion;
        motion.name = "move";
        motion.subsystem = "geo-test";
        motion.query = ships.get();
        motion.writes = {e::type_id<geo::WorldPosition>()};
        motion.each = &move_ships;
        (void)sim->add(motion);
    }
    // the bits of every WorldPosition, in entity order
    [[nodiscard]] std::uint64_t positions_hash() const {
        std::vector<double> bits;
        for (const e::Entity s : ids) {
            const geo::WorldPosition& p = *w.get_read<geo::WorldPosition>(s);
            bits.insert(bits.end(), {p.ecef.x, p.ecef.y, p.ecef.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w});
        }
        return jage::core::xxh64(bits.data(), bits.size() * sizeof(double));
    }
};

}  // namespace

JAGE_TEST(testset, karney_geodtest_within_15_nanometres) {
    std::string text, error;
    JAGE_CHECK(geo::read_test_set(JAGE_GEO_FIXTURES "/GeodTest-short.dat.gz", text, error));
    const geo::TestSetResult r = geo::run_test_set(text);
    std::printf("    %zu geodesics: inverse distance %.3g m, inverse azimuth %.3g m, direct %.3g m, direct backwards %.3g m (worst at line %zu)\n", r.lines,
                r.inverse_distance, r.inverse_azimuth, r.direct, r.direct_back, r.worst_line);
    JAGE_CHECK(r.error.empty() && r.lines == 10000);
    JAGE_CHECK(r.worst() < 15e-9);  // Karney (2013): 15 nm on WGS84
    // a malformed line is named
    JAGE_CHECK(geo::run_test_set("1 0 2 3\n").error.find("line 1") == 0);
    JAGE_CHECK(geo::run_test_set("1 0 2 3 x 5 6 7 8 9\n").error.find("line 1") == 0);
    JAGE_CHECK(!geo::read_test_set(JAGE_GEO_FIXTURES "/missing.dat", text, error) && error.find("cannot read") == 0);
    // truncated gzip files are refused: the magic alone, cut headers, the real file cut in half
    const jage::test::TempDir dir_tmp_1("geo-gz", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    std::vector<std::uint8_t> full;
    JAGE_CHECK(jage::platform::read_file(JAGE_GEO_FIXTURES "/GeodTest-short.dat.gz", full) && full.size() > 1000);
    std::vector<std::uint8_t> extra(18, 0);
    extra[0] = 0x1F; extra[1] = 0x8B; extra[2] = 8; extra[3] = 4; extra[10] = 0xFF; extra[11] = 0xFF;
    std::vector<std::uint8_t> named(18, 'a');
    named[0] = 0x1F; named[1] = 0x8B; named[2] = 8; named[3] = 8 | 16 | 2;
    const std::vector<std::uint8_t> cases[] = {{0x1F, 0x8B}, extra, named, std::vector<std::uint8_t>(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(full.size() / 2))};
    int n = 0;
    for (const std::vector<std::uint8_t>& bytes : cases) {
        const std::string file = jage::platform::join(dir, "cut" + std::to_string(n++) + ".gz");
        JAGE_CHECK(jage::platform::write_file(file, bytes));
        std::string cut, why;
        const bool read = geo::read_test_set(file, cut, why);
        JAGE_CHECK(!read || geo::run_test_set(cut).lines < 10000);
        if (n <= 3) JAGE_CHECK(!read && why.find("truncated gzip") == 0);
    }
    (void)jage::platform::remove_directory(dir);
}

JAGE_TEST(testset, gzip_stream_inflating_past_its_trailer_size_is_refused) {
    // a gzip member of 4096 'x' (raw deflate by zlib, 20 bytes) whose trailer states `size` and `crc`
    auto gzip = [](std::uint32_t crc, std::uint32_t size) {
        std::vector<std::uint8_t> b{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 0xFF, 0xED, 0xC1, 0x01, 0x0D, 0x00, 0x00, 0x00, 0xC2, 0xA0, 0xDA, 0x8F, 0x6F, 0x0F, 0x07, 0x14, 0x00, 0x00, 0x00, 0xF0, 0x6E};
        for (const std::uint32_t v : {crc, size}) for (int i = 0; i < 4; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        return b;
    };
    const jage::test::TempDir dir_tmp_2("geo-gz-size", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(jage::platform::create_directories(dir));
    const std::string file = jage::platform::join(dir, "x.gz");
    auto read = [&](const std::vector<std::uint8_t>& bytes) {
        std::string text, error;
        if (!jage::platform::write_file(file, bytes)) return std::string("not written");
        return geo::read_test_set(file, text, error) ? "read " + std::to_string(text.size()) : error.substr(error.find(": ") + 2);
    };
    JAGE_CHECK(read(gzip(0x3E1077C1u, 100)) == "deflate: output over its limit");
    JAGE_CHECK(read(gzip(0x3E1077C1u, 5000)) == "inflates to 4096 bytes, the gzip trailer says 5000");
    JAGE_CHECK(read(gzip(0x3E1077C2u, 4096)) == "gzip checksum mismatch");
    JAGE_CHECK(read(gzip(0x3E1077C1u, 4096)) == "read 4096");
    (void)jage::platform::remove_directory(dir);
}

JAGE_TEST(origin, two_hundred_kilometres_apart_below_a_millimetre_after_a_shift) {
    const geo::OriginProbeResult r = geo::measure_floating_origin(600, 200000);
    std::printf("    far ship %.3g m with the origin 200 km away; after the shift at step %llu: %.3g m, camera-relative %.3g m, per step %.3g m, rotation %.3g rad\n",
                r.far_error_fixed, static_cast<unsigned long long>(r.shift_step), r.far_error_floating, r.camera_relative, r.step_error, r.rotation_error);
    JAGE_CHECK(r.passed());
    JAGE_CHECK(r.far_error_fixed > 1e-3);         // without the shift float jitters by millimetres at 200 km
    JAGE_CHECK(r.far_error_floating < 1e-5);      // after it, micrometres
    JAGE_CHECK(r.shifts == 1 && r.shift_step == 301 && r.listener_calls == 1);
    JAGE_CHECK(r.simulation_identical);
}

JAGE_TEST(origin, flat_origin_shifts_without_geodetic_rotation) {
    const geo::OriginProbeResult r = geo::measure_floating_origin(600, 700000, true);
    JAGE_CHECK(r.passed());
    JAGE_CHECK(r.far_error_fixed > 1e-2);
    JAGE_CHECK(r.far_error_floating < 1e-5);
    JAGE_CHECK(r.shifts == 1 && r.shift_step == 301 && r.listener_calls == 1);
    JAGE_CHECK(r.simulation_identical);

    jage::scene::link_builtin_components();
    e::World w;
    sim::Simulation sim(w, 60);
    auto fo = geo::FloatingOrigin::flat(sim, Vec3d{700000.0, 0.0, 200000.0}, 500.0);
    JAGE_CHECK(fo->valid() && fo->space() == geo::WorldSpace::Flat);
    const jage::scene::SceneOrigin* so = jage::scene::find_scene_origin(w);
    JAGE_CHECK(so != nullptr && so->space == jage::scene::WorldSpace::Flat);
    const e::Entity ship = w.create<geo::WorldPosition, jage::scene::Transform>();
    w.get<geo::WorldPosition>(ship)->ecef = Vec3d{701000.25, 3.5, 200005.5};
    fo->set_focus(ship);
    geo::OriginShift captured{};
    int calls = 0;
    std::pair<geo::OriginShift*, int*> ctx{&captured, &calls};
    (void)fo->add_listener([](const geo::OriginShift& sh, void* u) {
        auto* p = static_cast<std::pair<geo::OriginShift*, int*>*>(u);
        *p->first = sh;
        ++(*p->second);
    }, &ctx);
    fo->sync_transforms();
    (void)sim.step_once();
    JAGE_CHECK(calls == 1 && captured.space == geo::WorldSpace::Flat);
    const jage::core::Quatd rot = captured.rotation();
    JAGE_CHECK(rot.x == 0.0 && rot.y == 0.0 && rot.z == 0.0 && rot.w == 1.0);
    const Vec3d mapped = captured.map(Vec3d{1000.25, 3.5, 5.5});
    JAGE_CHECK(std::fabs(mapped.x) < 1e-12 && std::fabs(mapped.y) < 1e-12 && std::fabs(mapped.z) < 1e-12);
    float mat[16]{};
    captured.matrix(mat);
    JAGE_CHECK(mat[0] == 1.0f && mat[5] == 1.0f && mat[10] == 1.0f && mat[15] == 1.0f);
    JAGE_CHECK(std::fabs(mat[12] + 1000.25f) < 1e-3f && std::fabs(mat[13] + 3.5f) < 1e-3f && std::fabs(mat[14] + 5.5f) < 1e-3f);
    const jage::schema::Vec3 tr = w.get_read<jage::scene::Transform>(ship)->position;
    JAGE_CHECK(std::fabs(tr.x) < 1e-5f && std::fabs(tr.y) < 1e-5f && std::fabs(tr.z) < 1e-5f);
}

JAGE_TEST(origin, focus_request_and_the_written_transforms) {
    Fleet f(3);
    geo::FloatingOrigin& o = *f.origin;
    JAGE_CHECK(o.valid() && o.entity().valid());
    const geo::WorldOrigin start = o.state();
    JAGE_CHECK(start.shifts == 0 && start.shift_distance == 1000 && start.frame_ecef.x == start.ecef.x && start.frame_ecef.y == start.ecef.y && start.frame_ecef.z == start.ecef.z);
    // the transforms are the positions relative to the origin in engine axes
    for (const e::Entity s : f.ids) {
        const Vec3d exact = g::to_local(o.frame(), f.w.get_read<geo::WorldPosition>(s)->ecef);
        JAGE_CHECK(dist(widen(f.w.get_read<jage::scene::Transform>(s)->position), exact) < 1e-3);
    }
    // the focus moves 8 m/s: after 125 s (12500 steps at 100 Hz) it is more than 1 km away and the origin follows once
    (void)f.sim->run(13000);
    const geo::WorldOrigin moved = o.state();
    JAGE_CHECK(moved.shifts == 1 && moved.shifted_at > 12400 && moved.shifted_at < 12600);
    JAGE_CHECK(moved.frame_ecef.x == start.frame_ecef.x && moved.frame_ecef.y == start.frame_ecef.y && moved.frame_ecef.z == start.frame_ecef.z);
    JAGE_CHECK(dist(moved.ecef, f.w.get_read<geo::WorldPosition>(f.ids[0])->ecef) < 8 * 0.01 * 600);
    // a request moves the origin at the next step whatever the distance; then the focus pulls it back past 1 km
    const Vec3d target = f.w.get_read<geo::WorldPosition>(f.ids[2])->ecef;
    o.request(target);
    JAGE_CHECK(o.state().requested && o.state().shifts == 1);
    (void)f.sim->run(1);
    const geo::WorldOrigin requested = o.state();
    JAGE_CHECK(!requested.requested && requested.shifts == 2 && requested.ecef.x == target.x && requested.shifted_at == f.sim->step());
    (void)f.sim->run(1);
    JAGE_CHECK(o.state().shifts == 3);  // ship 0 is 6 km from ship 2
    // without a focus the origin stays
    o.set_focus(e::kNullEntity);
    (void)f.sim->run(50000);
    JAGE_CHECK(o.state().shifts == 3);
    // a child entity keeps its local Transform
    const e::Entity child = f.w.create<geo::WorldPosition, jage::scene::Transform>();
    f.w.get<jage::scene::Transform>(child)->position = {1, 2, 3};
    JAGE_CHECK(e::set_parent(f.w, child, f.ids[0]));
    o.request(f.w.get_read<geo::WorldPosition>(f.ids[1])->ecef);
    (void)f.sim->run(2);
    JAGE_CHECK(f.w.get_read<jage::scene::Transform>(child)->position.y == 2);
}

namespace {
// a system first after geo-origin: the worst distance of ship 0's Transform from its position in the frame of the origin and SceneOrigin now
struct FrameProbe {
    e::Entity ship;
    double worst = 0;
    bool stamped = true;
    static void run(e::World& w, const sim::Tick&, void* user) {
        FrameProbe& p = *static_cast<FrameProbe*>(user);
        e::Query origins(w, e::QueryDesc{{e::type_id<geo::WorldOrigin>()}, {}, {}, {}, true});
        for (e::ChunkView& v : origins.chunks()) {
            if (v.count == 0) continue;
            const geo::WorldOrigin& o = v.get_read<geo::WorldOrigin>()[0];
            const Vec3d exact = g::to_local(geo::origin_frame(o), w.get_read<geo::WorldPosition>(p.ship)->ecef);
            p.worst = std::max(p.worst, dist(widen(w.get_read<jage::scene::Transform>(p.ship)->position), exact));
            const jage::scene::SceneOrigin* so = w.get_read<jage::scene::SceneOrigin>(v.entities()[0]);
            p.stamped = p.stamped && so != nullptr && std::memcmp(&so->ecef, &o.ecef, sizeof o.ecef) == 0 && so->moves == o.shifts;
        }
    }
};
}  // namespace

// Acceptance: in the step of a move every root Transform is in the new frame before any other system reads it, the SceneOrigin with it.
JAGE_TEST(origin, a_move_writes_every_root_in_the_new_frame_first) {
    Fleet f(3);
    FrameProbe probe{f.ids[0]};
    sim::System s;
    s.name = "frame-probe";
    s.subsystem = "geo-test";
    s.order = std::numeric_limits<std::int32_t>::min() + 1;
    s.main = &FrameProbe::run;
    s.user = &probe;
    JAGE_CHECK(f.sim->add(s) != sim::kNoSystem);
    (void)f.sim->run(13000);
    std::printf("frame probe: %llu moves, ship 0 at most %.6f m from its place in the frame of the step\n", static_cast<unsigned long long>(f.origin->state().shifts), probe.worst);
    JAGE_CHECK(f.origin->state().shifts == 1 && probe.worst < 1e-3 && probe.stamped);
}

JAGE_TEST(origin, a_move_carries_roots_without_a_world_position_and_watches_map_what_it_wrote) {
    // a root without a WorldPosition (a camera, a body only physics moves) stayed where it was in the old frame: 1 km off at a move
    Fleet f(3, 8, true, 1e9);
    const e::Entity loose = f.w.create<jage::scene::Transform>();
    jage::scene::Transform& lt = *f.w.get<jage::scene::Transform>(loose);
    lt.position = {12.5f, 3.0f, -40.0f};
    lt.rotation = {0.0f, 0.38268343f, 0.0f, 0.92387953f};
    jage::scene::OriginWatch watch(f.w);
    (void)watch.moved();
    const jage::scene::Transform loose_before = *f.w.get_read<jage::scene::Transform>(loose), ship_before = *f.w.get_read<jage::scene::Transform>(f.ids[2]);
    f.origin->request(g::to_ecef({54.51, 10.51, 0}));  // about 1.3 km away
    (void)f.sim->run(1);
    JAGE_CHECK(watch.moved());
    const auto off = [](jage::schema::Vec3 a, jage::schema::Vec3 b) { return std::sqrt(static_cast<double>((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z))); };
    const jage::scene::Transform& la = *f.w.get_read<jage::scene::Transform>(loose);
    const jage::schema::Quat want = watch.map_rotation(loose_before.rotation);
    const double loose_off = off(la.position, watch.map(loose_before.position));
    const double turn = std::fabs(static_cast<double>(la.rotation.x * want.x + la.rotation.y * want.y + la.rotation.z * want.z + la.rotation.w * want.w));
    // a ship with a WorldPosition moved 8 to 10 m/s for 10 ms: the watch's map of its old Transform is within that of the new one
    const double ship_off = off(f.w.get_read<jage::scene::Transform>(f.ids[2])->position, watch.map(ship_before.position));
    std::printf("move of 1.3 km: loose root %.6f m from its mapped place (rotation dot %.9f), ship %.4f m\n", loose_off, turn, ship_off);
    JAGE_CHECK(loose_off < 1e-3 && turn > 0.9999999 && ship_off < 0.2);
    // a hand-written origin is the same move: every root in its frame in that step, the listeners told of a move, not a restore
    struct Told { int moves = 0, restores = 0; static void on(const geo::OriginShift& s, void* u) { auto& c = *static_cast<Told*>(u); (s.restored ? c.restores : c.moves) += 1; } } told;
    (void)f.origin->add_listener(&Told::on, &told);
    const jage::schema::Vec3 loose_kept = f.w.get_read<jage::scene::Transform>(loose)->position;
    f.w.get<geo::WorldOrigin>(f.origin->entity())->ecef = g::to_ecef({54.52, 10.49, 0});
    (void)f.sim->run(1);
    JAGE_CHECK(watch.moved());
    const double hand_off = off(f.w.get_read<jage::scene::Transform>(loose)->position, watch.map(loose_kept));
    std::printf("hand-written origin: loose root %.6f m from its mapped place, %d moves and %d restores told\n", hand_off, told.moves, told.restores);
    JAGE_CHECK(hand_off < 1e-3 && told.moves == 1 && told.restores == 0 && f.origin->state().shifts == 2);
}

// A template's root is no place of the world: both ways of moving the origin leave it as it was authored
JAGE_TEST(origin, a_move_leaves_a_templates_root_as_authored) {
    namespace scene = jage::scene;
    Fleet f(3, 8, true, 1e9);
    const e::Entity authored = f.w.create<scene::Transform, scene::PrefabTemplate>(), loose = f.w.create<scene::Transform>();
    f.w.set_enabled(authored, false);
    for (const e::Entity x : {authored, loose}) f.w.get<scene::Transform>(x)->position = {12.5f, 3.0f, -40.0f};
    const scene::Transform was = *f.w.get_read<scene::Transform>(authored);
    const auto stands = [&](e::Entity x) { return std::memcmp(f.w.get_read<scene::Transform>(x), &was, sizeof was) == 0; };
    f.origin->request(g::to_ecef({54.51, 10.51, 0}));
    (void)f.sim->run(1);
    JAGE_CHECK(f.origin->state().shifts == 1 && stands(authored) && !stands(loose));
    JAGE_CHECK(geo::rebase_origin_immediate(f.w, g::to_ecef({54.52, 10.49, 0})));
    JAGE_CHECK(f.origin->state().shifts == 2 && stands(authored));
}

// A sheared root stands by its matrix, which stayed behind at a move: both ways of moving the origin map it now
JAGE_TEST(origin, a_move_carries_a_sheared_root_by_its_matrix) {
    Fleet f(3, 8, true, 1e9);
    const e::Entity loose = f.w.create<jage::scene::Transform, jage::scene::AffineTransform>();
    jage::scene::AffineTransform& a = *f.w.get<jage::scene::AffineTransform>(loose);
    a.matrix[3] = 0.5;  // y leans over x
    a.matrix[9] = 12.5; a.matrix[10] = 3; a.matrix[11] = -40;
    jage::scene::OriginWatch watch(f.w);
    (void)watch.moved();
    const auto follows = [&](const jage::scene::AffineTransform& was, const char* how) {
        JAGE_CHECK(watch.moved());
        const double* m = f.w.get_read<jage::scene::AffineTransform>(loose)->matrix;
        // the matrix's place and the tip of its y axis, a point of the body, both where the shift maps them
        const auto off = [](const double* at, const double* axis, jage::schema::Vec3 to) {
            const double d[3] = {at[0] + axis[0] - static_cast<double>(to.x), at[1] + axis[1] - static_cast<double>(to.y), at[2] + axis[2] - static_cast<double>(to.z)};
            return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        };
        const double none[3] = {0, 0, 0};
        const auto at = [&](double x, double y, double z) { return jage::schema::Vec3{static_cast<float>(was.matrix[9] + x), static_cast<float>(was.matrix[10] + y), static_cast<float>(was.matrix[11] + z)}; };
        const double place = off(m + 9, none, watch.map(at(0, 0, 0))), tip = off(m + 9, m + 3, watch.map(at(was.matrix[3], was.matrix[4], was.matrix[5])));
        std::printf("%s: the sheared root %.6f m from its mapped place, its axis' tip %.6f m\n", how, place, tip);
        JAGE_CHECK(place < 1e-3 && tip < 1e-3);
    };
    jage::scene::AffineTransform was = a;
    f.origin->request(g::to_ecef({54.51, 10.51, 0}));  // about 1.3 km away
    (void)f.sim->run(1);
    follows(was, "a requested move");
    was = *f.w.get_read<jage::scene::AffineTransform>(loose);
    JAGE_CHECK(geo::rebase_origin_immediate(f.w, g::to_ecef({54.52, 10.49, 0})));
    follows(was, "an immediate one");
}

JAGE_TEST(listeners, a_physics_side_table_follows_the_shift) {
    Fleet f(3, 4);
    // a float side table of a physics engine: positions relative to the origin, remapped by the listener at a shift
    struct SideTable {
        std::vector<Vec3d> positions;
        std::vector<geo::OriginShift> shifts;
        static void on_shift(const geo::OriginShift& s, void* user) {
            auto& t = *static_cast<SideTable*>(user);
            for (Vec3d& p : t.positions) p = s.map(p);
            t.shifts.push_back(s);
        }
    };
    SideTable table;
    for (const e::Entity s : f.ids) table.positions.push_back(g::to_local(f.origin->frame(), f.w.get_read<geo::WorldPosition>(s)->ecef));
    std::vector<std::string> order;
    struct Named {
        std::vector<std::string>* order;
        const char* name;
        static void on_shift(const geo::OriginShift&, void* user) { auto& n = *static_cast<Named*>(user); n.order->push_back(n.name); }
    };
    Named first{&order, "first"}, second{&order, "second"}, removed{&order, "removed"};
    const std::uint32_t id = f.origin->add_listener(&SideTable::on_shift, &table);
    (void)f.origin->add_listener(&Named::on_shift, &first);
    const std::uint32_t gone = f.origin->add_listener(&Named::on_shift, &removed);
    (void)f.origin->add_listener(&Named::on_shift, &second);
    f.origin->remove_listener(gone);
    // positions as they were before the step: a shift at the start of the step remaps them before the motion
    std::vector<Vec3d> before_ecef;
    for (const e::Entity s : f.ids) before_ecef.push_back(f.w.get_read<geo::WorldPosition>(s)->ecef);
    f.origin->request(g::to_ecef({54.9, 11.9, 0}));  // about 100 km away
    (void)f.sim->run(1);
    JAGE_CHECK(table.shifts.size() == 1 && table.shifts[0].step == 1);
    JAGE_CHECK((order == std::vector<std::string>{"first", "second"}));
    const geo::OriginShift& shift = table.shifts[0];
    for (std::size_t i = 0; i < f.ids.size(); ++i) {
        const Vec3d fresh = g::to_local(shift.to, before_ecef[i]);
        JAGE_CHECK(dist(table.positions[i], fresh) < 1e-6);
    }
    // the float matrix for the renderer's previous-frame matrices maps like `map`
    float m[16];
    shift.matrix(m);
    const Vec3d p{120.5, -3.25, 980};
    const Vec3d expect = shift.map(p);
    double md[16];
    for (int i = 0; i < 16; ++i) md[i] = static_cast<double>(m[i]);
    const Vec3d viam{md[0] * p.x + md[4] * p.y + md[8] * p.z + md[12], md[1] * p.x + md[5] * p.y + md[9] * p.z + md[13], md[2] * p.x + md[6] * p.y + md[10] * p.z + md[14]};
    JAGE_CHECK(dist(viam, expect) < 0.05 && m[15] == 1.0f && m[3] == 0.0f);
    JAGE_CHECK(dist(jage::core::geo::rotate(shift.rotation(), {0, 0, -1}), shift.map_direction({0, 0, -1})) < 1e-12);
    f.origin->remove_listener(id);
    f.origin->request(g::to_ecef({54.5, 10.5, 0}));
    (void)f.sim->run(1);
    JAGE_CHECK(table.shifts.size() == 1 && order.size() == 4);
}

JAGE_TEST(determinism, positions_ignore_the_origin_and_hashes_ignore_workers) {
    // the simulation state is the same bits without a floating origin and with shift distances that move it at other steps
    std::vector<std::uint64_t> reference;
    {
        Fleet f(6, 9, false);
        for (int k = 0; k < 3000; ++k) { (void)f.sim->run(1); reference.push_back(f.positions_hash()); }
    }
    for (const double shift : {50.0, 200.0, 5000.0}) {
        Fleet f(6, 9, true, shift);
        std::vector<std::uint64_t> seq;
        for (int k = 0; k < 3000; ++k) { (void)f.sim->run(1); seq.push_back(f.positions_hash()); }
        std::printf("    shift distance %.0f m: %llu shifts\n", shift, static_cast<unsigned long long>(f.origin->state().shifts));
        JAGE_CHECK(seq == reference);
        JAGE_CHECK(shift > 1000 || f.origin->state().shifts > 0);
    }
    // the whole world hash, origin and transforms included, is the same with 1, 2 and 4 workers
    std::vector<std::uint64_t> runs[3];
    const unsigned workers[3] = {1, 2, 4};
    const bool was = jage::jobs::started();
    const unsigned previous = jage::jobs::worker_count();
    for (int r = 0; r < 3; ++r) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers[r]);
        e::World w;
        sim::Simulation s(w, 100);
        std::string error;
        const std::unique_ptr<sim::ScenarioData> data = sim::create_scenario("geo-ships", s, w, 11, 40, error);
        JAGE_CHECK(data != nullptr);
        if (data == nullptr) break;
        for (int k = 0; k < 400; ++k) { (void)s.run(1); runs[r].push_back(e::world_hash(w)); }
    }
    jage::jobs::stop();
    if (was) jage::jobs::start(previous);
    JAGE_CHECK(runs[0] == runs[1] && runs[0] == runs[2]);
}

JAGE_TEST(snapshot, the_origin_is_world_state) {
    // an uninterrupted run against one baked at step 250 and loaded anew: the origin is a component
    Fleet full(3, 9, true, 10);
    (void)full.sim->run(500);
    Fleet first(3, 9, true, 10);
    (void)first.sim->run(250);
    JAGE_CHECK(first.origin->state().shifts >= 1);
    const std::vector<std::uint8_t> bytes = e::bake(first.w);
    const sim::TimeState time = first.sim->state();
    e::World w;
    std::vector<e::Entity> created;
    JAGE_CHECK(e::load_baked(w, bytes, &created));
    sim::Simulation s(w, 100);
    std::string error;
    JAGE_CHECK(s.restore(time, error));
    e::Query ships(w, e::QueryDesc{{e::type_id<GeoTestShip>(), e::type_id<geo::WorldPosition>()}, {}, {}, {}, false});
    sim::System motion;
    motion.name = "move";
    motion.subsystem = "geo-test";
    motion.query = &ships;
    motion.writes = {e::type_id<geo::WorldPosition>()};
    motion.each = &move_ships;
    (void)s.add(motion);
    geo::FloatingOrigin o(s, Vec3d{1, 2, 3});  // finds the loaded origin and creates none
    JAGE_CHECK(o.state().shifts == first.origin->state().shifts && o.state().ecef.x == first.origin->state().ecef.x);
    e::Query origins(w, e::QueryDesc{{e::type_id<geo::WorldOrigin>()}, {}, {}, {}, true});
    JAGE_CHECK(origins.entity_count() == 1);
    // the focus reference was remapped to the loaded ship 0
    const e::Entity focus = e::Entity::from_id(o.state().focus.id);
    JAGE_CHECK(w.alive(focus) && w.get_read<GeoTestShip>(focus) != nullptr && w.get_read<GeoTestShip>(focus)->speed == 9);
    (void)s.run(250);
    JAGE_CHECK(full.origin->state().shifts > first.origin->state().shifts);  // the origin moved after the cut too
    JAGE_CHECK(o.state().shifts == full.origin->state().shifts && o.state().shifted_at == full.origin->state().shifted_at);
    JAGE_CHECK(o.state().ecef.x == full.origin->state().ecef.x && o.state().ecef.y == full.origin->state().ecef.y && o.state().ecef.z == full.origin->state().ecef.z);
    // every ship: the same position bits and the same float transform
    int matched = 0;
    for (e::ChunkView& v : ships.chunks()) {
        const auto pos = v.get_read<geo::WorldPosition>();
        const auto tr = v.get_read<jage::scene::Transform>();
        const auto ship = v.get_read<GeoTestShip>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            for (const e::Entity ref : full.ids) {
                if (full.w.get_read<GeoTestShip>(ref)->speed != ship[i].speed) continue;
                const geo::WorldPosition& rp = *full.w.get_read<geo::WorldPosition>(ref);
                const jage::scene::Transform& rt = *full.w.get_read<jage::scene::Transform>(ref);
                JAGE_CHECK(std::memcmp(&rp, &pos[i], sizeof rp) == 0);
                JAGE_CHECK(std::memcmp(&rt.position, &tr[i].position, sizeof rt.position) == 0 && std::memcmp(&rt.rotation, &tr[i].rotation, sizeof rt.rotation) == 0);
                ++matched;
            }
        }
    }
    JAGE_CHECK(matched == 3);
}

// capture at step 250, restore and fork: steps 251 to 500 hash as the uninterrupted run
JAGE_TEST(snapshot, capture_restore_and_fork_continue_bit_for_bit_with_the_moved_origin) {
    std::vector<std::uint64_t> reference;
    {
        Fleet full(3, 9, true, 10);
        struct Count { int shifts = 0, restores = 0; static void on(const geo::OriginShift& s, void* u) { auto& c = *static_cast<Count*>(u); (s.restored ? c.restores : c.shifts)++; } } count;
        (void)full.origin->add_listener(&Count::on, &count);
        for (int k = 1; k <= 500; ++k) { (void)full.sim->run(1); if (k > 250) reference.push_back(e::world_hash(full.w)); }
        JAGE_CHECK(count.restores == 0 && count.shifts == static_cast<int>(full.origin->state().shifts) && count.shifts >= 3);
    }
    Fleet first(3, 9, true, 10);
    (void)first.sim->run(250);
    const geo::WorldOrigin at_capture = first.origin->state();
    JAGE_CHECK(at_capture.shifts >= 2);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(sim::capture(*first.sim, nullptr, bytes, error));
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(bytes, error);
    JAGE_CHECK(snap != nullptr);
    if (snap == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    for (const bool fork : {false, true}) {
        Fleet again(3, 9, true, 10);  // its origin is still on ship 0's start position
        struct Seen { std::vector<geo::OriginShift> all; static void on(const geo::OriginShift& s, void* u) { static_cast<Seen*>(u)->all.push_back(s); } } seen;
        (void)again.origin->add_listener(&Seen::on, &seen);
        sim::RestoreOptions o;
        o.fork = fork;
        JAGE_CHECK(sim::restore(snap, *again.sim, nullptr, error, o));
        if (!error.empty()) std::printf("    restore: %s\n", error.c_str());
        JAGE_CHECK(again.sim->step() == 250 && again.origin->state().ecef.x == at_capture.ecef.x && again.origin->state().shifts == at_capture.shifts);
        JAGE_CHECK(seen.all.empty());  // nothing is announced before the next step
        const std::uint64_t restored_hash = e::world_hash(again.w);
        std::vector<std::uint64_t> hashes;
        for (int k = 0; k < 250; ++k) { (void)again.sim->run(1); hashes.push_back(e::world_hash(again.w)); }
        JAGE_CHECK(restored_hash == e::world_hash(first.w));
        JAGE_CHECK(hashes == reference);
        // the first announcement is the restore: from the origin the listeners knew (ship 0's start) onto the snapshot's origin
        JAGE_CHECK(!seen.all.empty() && seen.all[0].restored && seen.all[0].step == 251);
        if (!seen.all.empty()) {
            JAGE_CHECK(dist(seen.all[0].to.origin, at_capture.ecef) < 1e-9 && dist(seen.all[0].from.origin, geo::from_geodetic({54.5, 10.5, 0}).ecef) < 1e-9);
            for (std::size_t i = 1; i < seen.all.size(); ++i) JAGE_CHECK(!seen.all[i].restored);
        }
    }
    // a restore onto the origin the listeners already know announces nothing
    {
        Fleet same(3, 9, true, 10);
        (void)same.sim->run(250);
        int calls = 0;
        (void)same.origin->add_listener([](const geo::OriginShift& s, void* u) { if (s.restored) ++*static_cast<int*>(u); }, &calls);
        JAGE_CHECK(sim::restore(snap, *same.sim, nullptr, error));
        (void)same.sim->run(1);
        JAGE_CHECK(calls == 0);
    }
}

JAGE_TEST(origin, non_finite_positions_reach_no_undefined_behaviour) {
    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    Fleet f(4, 3);
    const geo::WorldOrigin before = f.origin->state();
    f.w.get<geo::WorldPosition>(f.ids[1])->ecef = {nan, 1, 2};
    f.w.get<geo::WorldPosition>(f.ids[2])->ecef = {inf, -inf, 5};
    f.w.get<geo::WorldPosition>(f.ids[3])->ecef = {1e300, 4e6, -1e300};
    f.origin->set_focus(f.ids[1]);
    (void)f.sim->run(5);
    JAGE_CHECK(f.origin->state().shifts == before.shifts && f.origin->state().ecef.x == before.ecef.x);
    const jage::schema::Vec3 good = f.w.get_read<jage::scene::Transform>(f.ids[0])->position;
    JAGE_CHECK(std::isfinite(good.x) && std::isfinite(good.y) && std::isfinite(good.z));
    for (int i = 1; i <= 3; ++i) {
        const jage::schema::Vec3 bad = f.w.get_read<jage::scene::Transform>(f.ids[static_cast<std::size_t>(i)])->position;
        JAGE_CHECK(!std::isfinite(bad.x) || !std::isfinite(bad.y) || !std::isfinite(bad.z));
    }
    // the float of a finite position beyond float's range saturates
    const jage::schema::Vec3 far = geo::to_render(f.origin->frame(), {1e300, 0, 0});
    JAGE_CHECK(std::isinf(far.x) || std::isinf(far.y) || std::isinf(far.z));
    // a NaN request moves the origin to NaN, a later finite request brings it back
    f.origin->request({nan, 0, 0});
    (void)f.sim->run(1);
    f.origin->request(g::to_ecef({54.5, 10.5, 0}));
    (void)f.sim->run(1);
    JAGE_CHECK(std::isfinite(f.origin->state().ecef.x) && f.origin->state().shifts == before.shifts + 2);
    JAGE_CHECK(std::isfinite(f.w.get_read<jage::scene::Transform>(f.ids[0])->position.x));
}

JAGE_TEST(cli, geo_command_twins) {
    const std::string exe = jage::platform::executable_path();
    jage::platform::ProcessResult out;
    const std::string_view convert[] = {"geo", "convert", "33.3", "44.4", "6000"};
    JAGE_CHECK(jage::test::run_process(exe, convert, out));
    JAGE_CHECK(out.stdout_text.find("ecef 3816209.60") != std::string::npos && out.stdout_text.find("tile ") != std::string::npos);
    const std::string_view back[] = {"geo", "convert", "--ecef", "30000", "30000", "0"};
    JAGE_CHECK(jage::test::run_process(exe, back, out) && out.stdout_text.find("geodetic 6.483") != std::string::npos);
    const std::string_view inverse[] = {"geo", "inverse", "40.639722", "-73.778889", "1.359167", "103.989444"};
    JAGE_CHECK(jage::test::run_process(exe, inverse, out));
    JAGE_CHECK(out.stdout_text.find("geodesic distance 1534762") != std::string::npos && out.stdout_text.find("rhumb distance 1852356") != std::string::npos);
    char expect[64];
    const g::GeodesicDirect d = g::geodesic_direct(54.5, 10.5, 90, 200000);
    std::snprintf(expect, sizeof expect, "geodesic %.12f %.12f", d.lat2, d.lon2);
    const std::string_view direct[] = {"geo", "direct", "54.5", "10.5", "90", "200000"};
    JAGE_CHECK(jage::test::run_process(exe, direct, out) && out.stdout_text.find(expect) == 0);
    const std::string_view horizon[] = {"geo", "horizon", "20", "10"};
    JAGE_CHECK(jage::test::run_process(exe, horizon, out) && out.stdout_text.find("radar-horizon 31") != std::string::npos);
    const std::string_view grad[] = {"geo", "horizon", "20", "--gradient", "-40"};
    JAGE_CHECK(jage::test::run_process(exe, grad, out) && out.stdout_text.find("k 1.34") == 0);
    const std::string_view los[] = {"geo", "los", "54.5", "10.5", "20", "54.5", "10.9", "10"};
    JAGE_CHECK(jage::test::run_process(exe, los, out) && out.stdout_text.find("visible") == 0);
    const std::string_view tile[] = {"geo", "tile", "54.55", "10.5", "--rows", "1800"};
    JAGE_CHECK(jage::test::run_process(exe, tile, out) && out.stdout_text.find("tile 1445 ") == 0);
    const std::string_view local[] = {"geo", "local", "33", "44", "20", "33.3", "44.4", "6000"};
    JAGE_CHECK(jage::test::run_process(exe, local, out) && out.stdout_text.find("enu 37288.97") == 0);
    const std::string_view set[] = {"geo", "test-set", JAGE_GEO_FIXTURES "/GeodTest-short.dat.gz"};
    JAGE_CHECK(jage::test::run_process(exe, set, out) && out.stdout_text.find("lines 10000") == 0);
    const std::string_view origin[] = {"geo", "origin", "--steps", "200"};
    JAGE_CHECK(jage::test::run_process(exe, origin, out) && out.stdout_text.find("pass") != std::string::npos);
    // refusals
    const std::string_view bad_lat[] = {"geo", "convert", "91", "0"};
    JAGE_CHECK(jage::test::run_process(exe, bad_lat, out, 2));
    const std::string_view bad_num[] = {"geo", "inverse", "1", "2", "x", "4"};
    JAGE_CHECK(jage::test::run_process(exe, bad_num, out, 2));
    const std::string_view unknown[] = {"geo", "nowhere"};
    JAGE_CHECK(jage::test::run_process(exe, unknown, out, 2));
}

JAGE_TEST(probe, test_scene) {
    int found = 0;
    for (const jage::core::Probe& p : jage::core::probes()) {
        if (p.subsystem != "geo") continue;
        ++found;
        JAGE_CHECK(p.name == "floating-origin" && p.fn());
    }
    JAGE_CHECK(found == 1);
}

namespace {

e::Entity origin_entity(e::World& w) {
    e::QueryDesc d;
    d.all = {e::type_id<geo::WorldOrigin>()};
    e::Query q(w, d);
    for (const e::ChunkView& v : q.chunks()) if (v.count != 0) return v.entities()[0];
    return {};
}

void geo_inputs_before(e::World& w, std::uint64_t step) {
    if (step % 700 == 0) {
        const e::Entity o = origin_entity(w);
        geo::WorldOrigin v = *w.get_read<geo::WorldOrigin>(o);
        v.request = jage::schema::Vec3d{v.ecef.x + 3000.0 + static_cast<double>(step % 13), v.ecef.y - 2000.0, v.ecef.z + 1500.0};
        v.requested = true;
        w.commands().set(o, v);
    }
    if (step % 1100 == 0) {
        e::QueryDesc d;
        d.all = {e::type_id<geo::WorldPosition>()};
        e::Query q(w, d);
        for (const e::ChunkView& v : q.chunks())
            if (v.count > 3) {
                geo::WorldPosition p = *w.get_read<geo::WorldPosition>(v.entities()[3]);
                p.ecef.x += 25.0;
                w.commands().set(v.entities()[3], p);
                break;
            }
    }
}

}  // namespace

JAGE_TEST(run, geo_ships_with_a_moving_origin_replay_and_seek) {
    constexpr std::uint64_t kSteps = 12'000;
    std::vector<std::uint64_t> reference;
    sim::Recording rec;
    std::uint64_t shifts = 0;
    {
        e::World w;
        sim::Simulation s(w, sim::scenario_base_hz("geo-ships"));
        std::string error;
        const std::unique_ptr<sim::ScenarioData> d = sim::create_scenario("geo-ships", s, w, 21, 40, error);
        JAGE_CHECK(d != nullptr);
        sim::RecordOptions o;
        o.keyframe_every = 2500;
        std::unique_ptr<sim::Recorder> r = sim::Recorder::start(s, d.get(), o, error);
        JAGE_CHECK(r != nullptr);
        for (std::uint64_t k = 1; k <= kSteps; ++k) {
            geo_inputs_before(w, k);
            (void)s.step_once();
            reference.push_back(e::world_hash(w));
        }
        shifts = w.get_read<geo::WorldOrigin>(origin_entity(w))->shifts;
        JAGE_CHECK(r->finish(rec, error));
    }
    std::printf("    %llu origin shifts, inputs on %llu steps, log %llu bytes, %zu keyframes\n", static_cast<unsigned long long>(shifts),
                static_cast<unsigned long long>(rec.manifest.input_steps), static_cast<unsigned long long>(rec.manifest.log_bytes), rec.manifest.keyframes.size());
    JAGE_CHECK(shifts >= kSteps / 700 && rec.manifest.final_hash == reference.back());
    std::string error;
    std::unique_ptr<sim::Replay> rp = sim::Replay::open(rec, sim::ReplayOptions{}, error);
    JAGE_CHECK(rp != nullptr && rp->build(error));
    (void)rp->run_to_end();
    JAGE_CHECK(!rp->diverged() && rp->checked_steps() == kSteps && e::world_hash(*rp->world()) == reference.back());
    JAGE_CHECK(rp->world()->get_read<geo::WorldOrigin>(origin_entity(*rp->world()))->shifts == shifts);
    for (const std::uint64_t target : {std::uint64_t{7'300}, std::uint64_t{2'500}, std::uint64_t{11'999}, std::uint64_t{701}, std::uint64_t{7'300}}) {
        JAGE_CHECK(rp->seek(target, error) && rp->simulation()->step() == target);
        JAGE_CHECK(e::world_hash(*rp->world()) == reference[static_cast<std::size_t>(target - 1)]);
    }
    JAGE_CHECK(!rp->diverged());
}

JAGE_TEST(origin, rebase_origin_immediate_shifts_positioned_and_loose_and_guards_same_bits) {
    namespace scene = jage::scene;
    e::World w;
    // Authored WorldOrigin without SceneOrigin: rebase_origin_immediate must add and stamp SceneOrigin.
    const e::Entity origin = w.create<geo::WorldOrigin>();
    const jage::core::Vec3d start_ecef = g::to_ecef({48.1351, 11.5820, 520.0});
    w.get<geo::WorldOrigin>(origin)->ecef = start_ecef;
    w.get<geo::WorldOrigin>(origin)->frame_ecef = start_ecef;

    const jage::core::Vec3d target_ecef = g::to_ecef({48.1400, 11.5900, 520.0});
    const e::Entity positioned = w.create<geo::WorldPosition, scene::Transform>();
    w.get<geo::WorldPosition>(positioned)->ecef = target_ecef;
    const e::Entity loose = w.create<scene::Transform>();
    w.get<scene::Transform>(loose)->position = {10.0f, 2.0f, -5.0f};

    JAGE_CHECK(geo::rebase_origin_immediate(w, target_ecef));
    JAGE_CHECK(w.has<scene::SceneOrigin>(origin));
    JAGE_CHECK(w.get_read<geo::WorldOrigin>(origin)->shifts == 1);
    JAGE_CHECK(w.get_read<scene::SceneOrigin>(origin)->moves == 1);
    const geo::WorldOrigin& world_origin = *w.get_read<geo::WorldOrigin>(origin);
    const scene::SceneOrigin& scene_origin = *w.get_read<scene::SceneOrigin>(origin);
    JAGE_CHECK(world_origin.frame_ecef.x == start_ecef.x && world_origin.frame_ecef.y == start_ecef.y && world_origin.frame_ecef.z == start_ecef.z);
    JAGE_CHECK(scene_origin.frame_ecef.x == start_ecef.x && scene_origin.frame_ecef.y == start_ecef.y && scene_origin.frame_ecef.z == start_ecef.z);
    const scene::Transform pt = *w.get_read<scene::Transform>(positioned);
    JAGE_CHECK(std::fabs(pt.position.x) < 1e-3f && std::fabs(pt.position.y) < 1e-3f && std::fabs(pt.position.z) < 1e-3f);
    const scene::Transform lt_after = *w.get_read<scene::Transform>(loose);
    JAGE_CHECK(std::fabs(lt_after.position.x - 10.0f) > 1.0f || std::fabs(lt_after.position.z + 5.0f) > 1.0f);

    // Repeating with bit-identical target_ecef must not increment shifts or perturb loose root bits.
    JAGE_CHECK(geo::rebase_origin_immediate(w, target_ecef));
    JAGE_CHECK(w.get_read<geo::WorldOrigin>(origin)->shifts == 1);
    const scene::Transform lt_same = *w.get_read<scene::Transform>(loose);
    JAGE_CHECK(std::memcmp(&lt_after, &lt_same, sizeof(scene::Transform)) == 0);

    // an origin without an authored frame is refused by both, its ecef untouched and no SceneOrigin stamped
    e::World bare;
    const e::Entity unframed = bare.create<geo::WorldOrigin>();
    bare.get<geo::WorldOrigin>(unframed)->ecef = start_ecef;
    JAGE_CHECK(!geo::rebase_origin_immediate(bare, target_ecef) && bare.get_read<geo::WorldOrigin>(unframed)->ecef.x == start_ecef.x);
    sim::Simulation bare_sim(bare, 60);
    const geo::FloatingOrigin refused(bare_sim);
    JAGE_CHECK(!refused.valid() && refused.error().find("authored frame") != std::string::npos && !bare.has<scene::SceneOrigin>(unframed));
}

JAGE_TEST(origin, immediate_flat_rebase_translates_without_turning_the_axes) {
    namespace scene = jage::scene;
    e::World w;
    const auto origin = w.create<geo::WorldOrigin>();
    w.get<geo::WorldOrigin>(origin)->space = scene::WorldSpace::Flat;
    w.get<geo::WorldOrigin>(origin)->ecef = {700000.0, 0.0, 400000.0};
    const auto ship = w.create<scene::WorldPosition, scene::Transform>();
    w.get<scene::WorldPosition>(ship)->ecef = {701000.125, 3.0, 400010.0};
    const auto loose = w.create<scene::Transform>();
    w.get<scene::Transform>(loose)->position = {2, 1, 0};
    JAGE_CHECK(geo::rebase_origin_immediate(w, {701000.0, 0.0, 400000.0}));
    const auto& position = w.get_read<scene::Transform>(ship)->position;
    const auto& other = *w.get_read<scene::Transform>(loose);
    JAGE_CHECK(w.get_read<scene::SceneOrigin>(origin)->space == scene::WorldSpace::Flat);
    JAGE_CHECK(position.x == 0.125f && position.y == 3 && position.z == 10);
    JAGE_CHECK(other.position.x == -998 && other.position.y == 1 && other.position.z == 0 && other.rotation.w == 1);
}
