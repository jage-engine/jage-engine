// Creatures driven from C# (manual 47, "A creature from spawn to attack range"): tests/services/Creatures.cs on a streamed world.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/soak.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace sc = jage::scene;
namespace st = jage::streaming;
namespace script = jage::scripting;
using nav::Vec3;
using jage::core::json::Array;
using jage::core::json::Object;
using jage::core::json::Value;

namespace {

constexpr float kFloor = 100;  // the pads lie this high, clear of the generated terrain

// The C# components of tests/services/Creatures.cs, field for field.
enum class Mode : std::uint8_t { Roam, Chase, Attack, Home, Flee };
struct Spawner {
    std::int32_t count = 0;
    float spread = 0, speed = 0, attack_range = 0, sight = 0, leash = 0, roam_radius = 0;
    bool done = false;
};
struct Creature {
    Mode mode = Mode::Roam;
    Vec3 home{};
    std::uint64_t prey = 0;
    float attack_range = 0, sight = 0, leash = 0, roam_radius = 0;
    float wait = 0, fall = 0;
    std::uint32_t roams = 0, swings = 0;
    bool afraid = false;
};
const jage::ecs::TypeId kSpawner = jage::core::fnv1a64("CreatureSpawner"), kCreature = jage::core::fnv1a64("Creature"), kPrey = jage::core::fnv1a64("CreaturePrey");

Value numbers(double x, double y, double z) { return Value(Array{Value(x), Value(y), Value(z)}); }

// A 3 x 3 world of 64 m cells whose southern row carries a floor pad a cell at 100 m, the middle one with a deck 4 m over its floor and
// five steps of 0.8 m up to it; NavSettings on the world document.
struct Stage {
    jage::test::TempDir folder;
    sc::Project project;
    st::MemoryWorld packages;
    bool ok = false;

    Stage() : folder("navigation-creatures", false) {
        jage::physics::link_physics_components();
        st::link_streaming_components();
        nav::link_navigation_components();
        nav::link_navigation_assets();
        sc::WorldSpec spec;
        spec.count_x = spec.count_z = 3;
        spec.cell = 64;
        spec.entities = sc::Distribution{4, 8, 8, 8, 40};
        spec.colliders = sc::Distribution{2, 4, 4, 4, 20};
        spec.terrain = 9;
        sc::WorldReport report;
        std::string error;
        if (!sc::generate_synthetic_world(folder.path(), spec, report, error) || !project.open(folder.path(), error)) { std::printf("    world: %s\n", error.c_str()); return; }
        sc::Document world;
        std::vector<sc::Issue> issues;
        const std::string wd = dir("world");
        if (!world.load(wd, issues)) return;
        world.singletons()["NavSettings"] = Value(Object{});
        if (!world.save(wd, issues)) return;
        for (int x = 0; x < 3; ++x) box(x, "floor", Vec3{32 + 64.0f * static_cast<float>(x), kFloor - 0.5f, 32}, Vec3{64, 1, 64});
        box(1, "deck", Vec3{108, kFloor + 3.75f, 48}, Vec3{16, 0.5f, 12});
        for (int i = 0; i < 5; ++i) {
            const float top = 0.8f * static_cast<float>(i + 1);
            box(1, "step " + std::to_string(i), Vec3{91 + 2.0f * static_cast<float>(i), kFloor + top * 0.5f, 48}, Vec3{2, top, 4});
        }
        ok = project.open(folder.path(), error) && st::bake_memory_world(project, "world", packages, error);
        if (!ok) std::printf("    bake: %s\n", error.c_str());
    }
    std::string dir(const std::string& name) const {
        std::string full, error;
        return project.scene_path(name, "", full, error) ? full : std::string();
    }
    void box(int cell, const std::string& name, Vec3 at, Vec3 size) const {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        const std::string d = dir("world/00" + std::to_string(cell) + "_000");
        JAGE_CHECK(doc.load(d, issues));
        sc::Entity& e = doc.create(name, sc::LocalId{}, sc::LocalId{}, 0x5200000000000000ull + jage::core::fnv1a64(name + std::to_string(cell)) % 0xffffffull);
        e.components["Transform"] = Value(Object{{"position", numbers(static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z))}});
        e.components["Collider"] = Value(Object{{"shape", Value(std::string("Box"))}, {"size", numbers(static_cast<double>(size.x), static_cast<double>(size.y), static_cast<double>(size.z))}});
        JAGE_CHECK(doc.save(d, issues));
    }
};

Stage& stage() {
    static Stage s;
    return s;
}

// A server's world: the residency's chunks about a source, the simulation at 30 Hz and the game's C# systems on it.
struct Server {
    jage::ecs::World world;
    st::Residency residency;
    sc::TransformSystem transforms;
    std::optional<jage::sim::Simulation> sim;
    std::optional<script::ScriptHost> host;
    jage::ecs::Entity source{};
    std::uint64_t tick = 0;

    // false without the runtime
    bool start(float source_x, std::int32_t radius = 1) {
        if (!jage::test::require_csharp()) return false;
        JAGE_CHECK(stage().ok);
        std::string error;
        st::ResidencyProfile profile = st::ResidencyProfile::server();
        profile.lead_ticks = 1;
        JAGE_CHECK(residency.attach(world, stage().packages.parsed, stage().packages.reader(), profile, error));
        source = world.create<sc::Transform, st::StreamingSource>();
        st::StreamingSource& s = *world.get<st::StreamingSource>(source);
        s.activate_radius = radius;
        s.load_radius = radius;
        s.linger_s = 0;
        move_source(source_x);
        JAGE_CHECK(world.set(world.create(), nav::NavSettings{}));
        sim.emplace(world, 30);
        host.emplace(world, *sim);
        const bool loaded = host->load_assembly(script::find_script_file("ServicesFixture.dll"), error);
        if (!loaded) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(loaded);
        return loaded;
    }
    void move_source(float x) { world.get<sc::Transform>(source)->position = Vec3{x, kFloor, 32}; }
    void step() {
        (void)transforms.update(world);
        residency.update(world, tick);
        residency.commit(world, tick);
        sim->step_once();
        ++tick;
    }
    bool resident(float x) const { return residency.activated(stage().packages.parsed.locate(static_cast<double>(x), 0, 32)); }

    template <typename T> T* row(jage::ecs::Entity e, jage::ecs::TypeId type) { return static_cast<T*>(world.get(e, type)); }
    const Vec3& at(jage::ecs::Entity e) const { return world.get_read<sc::Transform>(e)->position; }
    const nav::NavAgent& agent(jage::ecs::Entity e) const { return *world.get_read<nav::NavAgent>(e); }
    Creature& creature(jage::ecs::Entity e) { return *row<Creature>(e, kCreature); }

    jage::ecs::Entity spawner(Vec3 at, Spawner s) {
        const jage::ecs::Entity e = world.create();
        JAGE_CHECK(world.set(e, sc::Transform::from_position(at)) && world.add(e, kSpawner));
        std::memcpy(world.get(e, kSpawner), &s, sizeof s);
        return e;
    }
    jage::ecs::Entity prey(Vec3 at) {
        const jage::ecs::Entity e = world.create();
        JAGE_CHECK(world.set(e, sc::Transform::from_position(at)) && world.add(e, kPrey));
        return e;
    }
    std::vector<jage::ecs::Entity> creatures() {
        std::vector<jage::ecs::Entity> all;
        jage::ecs::Query q(world, jage::ecs::QueryDesc{{kCreature}, {}, {}, {}, false});
        for (jage::ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r) all.push_back(v.entities()[r]);
        std::sort(all.begin(), all.end(), [](jage::ecs::Entity a, jage::ecs::Entity b) { return a.id() < b.id(); });
        return all;
    }
    // steps until the spawners' chunks are active and every creature is there
    std::vector<jage::ecs::Entity> spawned(std::size_t count) {
        for (int i = 0; i < 120 && creatures().size() < count; ++i) step();
        const std::vector<jage::ecs::Entity> all = creatures();
        JAGE_CHECK(all.size() == count);
        return all;
    }
    std::size_t in(const std::vector<jage::ecs::Entity>& all, Mode mode) {
        return static_cast<std::size_t>(std::count_if(all.begin(), all.end(), [&](jage::ecs::Entity e) { return creature(e).mode == mode; }));
    }
};

float level(Vec3 a, Vec3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }
float apart(Vec3 a, Vec3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }

struct Pool {
    Pool() { jage::jobs::start(4); }
    ~Pool() { jage::jobs::stop(); }
};

}  // namespace

// Acceptance: 40 creatures spread about three spawners, follow their prey across a chunk border, stop at 3, 10 and 30 m, keep their radii
// apart, follow again when it moves, and two runs end on one world hash.
JAGE_TEST(creatures, forty_follow_a_moving_prey_across_a_border_and_stop_in_range) {
    const Pool pool;
    std::uint64_t hashes[2] = {0, 0};
    for (std::uint64_t& hash : hashes) {
        Server s;
        if (!s.start(64)) return;
        static constexpr float kRanges[] = {3, 10, 30}, kSpeeds[] = {1.1f, 1.8f, 2.5f};
        const Vec3 camp{24, kFloor, 32};
        for (int i = 0; i < 3; ++i) (void)s.spawner(camp, Spawner{i == 0 ? 14 : 13, 12, kSpeeds[i], kRanges[i], 200, 150, 0, false});
        const jage::ecs::Entity prey = s.prey(Vec3{80, kFloor, 24});
        const std::vector<jage::ecs::Entity> all = s.spawned(40);
        float spread = 0, least = 1e9f;
        for (const jage::ecs::Entity e : all) spread = std::max(spread, level(s.creature(e).home, camp));
        // until the first stands, two that walk keep their radii apart; the first two seconds pull the spread apart
        int walked = 0;
        bool stood = false;
        const auto step = [&] {
            s.step();
            if (++walked < 60 || stood || (stood = s.in(all, Mode::Attack) != 0)) return;
            for (std::size_t i = 0; i < all.size(); ++i)
                for (std::size_t k = i + 1; k < all.size(); ++k) {
                    const nav::NavAgent &a = s.agent(all[i]), &b = s.agent(all[k]);
                    if (a.state == nav::NavAgentState::Moving && b.state == nav::NavAgentState::Moving) least = std::min(least, level(s.at(all[i]), s.at(all[k])));
                }
        };
        const auto chase = [&](int limit) {
            int steps = 0;
            for (; steps < limit && s.in(all, Mode::Attack) < all.size(); ++steps) step();
            return steps;
        };
        const int first = chase(3000);
        std::uint32_t wrong = 0, crossed = 0;
        const auto in_range = [&] {
            for (const jage::ecs::Entity e : all) {
                const float d = apart(s.at(e), s.at(prey)), range = s.creature(e).attack_range;
                wrong += d > range + 0.01f || (range > 5 && d < range * 0.9f - 0.5f) ? 1u : 0u;
                crossed += s.at(e).x > 64 ? 1u : 0u;
            }
        };
        in_range();
        const std::uint64_t searches = nav::stats(s.world).searches;
        // the prey walks 30 m on at 2 m/s: they follow it with a search each time it moved half a metre, not each tick
        for (int i = 0; i < 450; ++i) {
            s.world.get<sc::Transform>(prey)->position.x += 2.0f / 30;
            step();
        }
        const int again = chase(3000);
        in_range();
        const std::uint64_t follow = nav::stats(s.world).searches - searches;
        std::printf("    spread %.2f m; all in range after %d steps, %u over the border; %d steps after the prey moved 30 m with %llu searches; nearest pair %.3f m, %u out of range\n", static_cast<double>(spread), first, crossed, again,
                    static_cast<unsigned long long>(follow), static_cast<double>(least), wrong);
        JAGE_CHECK(spread <= 12.001f && spread > 8);
        JAGE_CHECK(first < 3000 && again < 3000 && wrong == 0 && crossed >= 40);
        JAGE_CHECK(least > 0.7f);
        // 30 m are 60 half metres a creature, and a search a second while a crowd holds it back
        JAGE_CHECK(follow <= 40 * 90);
        hash = jage::ecs::world_hash(s.world);
    }
    std::printf("    world hash %016llx and %016llx\n", static_cast<unsigned long long>(hashes[0]), static_cast<unsigned long long>(hashes[1]));
    JAGE_CHECK(hashes[0] == hashes[1]);
}

// Acceptance: of two creatures over each other the one on the deck walks down the steps to prey under it, the one below straight on.
JAGE_TEST(creatures, one_on_a_deck_and_one_below_it_reach_the_same_prey) {
    const Pool pool;
    Server s;
    if (!s.start(64)) return;
    (void)s.spawner(Vec3{112, kFloor + 4, 48}, Spawner{1, 0.5f, 2.5f, 3, 60, 100, 0, false});
    (void)s.spawner(Vec3{112, kFloor, 48}, Spawner{1, 0.5f, 2.5f, 3, 60, 100, 0, false});
    const std::vector<jage::ecs::Entity> all = s.spawned(2);
    const bool first_on = s.at(all[0]).y > kFloor + 2;
    const jage::ecs::Entity on = all[first_on ? 0 : 1], below = all[first_on ? 1 : 0];
    JAGE_CHECK(std::fabs(s.at(on).y - kFloor - 4) < 0.2f && std::fabs(s.at(below).y - kFloor) < 0.2f);
    (void)s.prey(Vec3{104, kFloor, 48});
    float walked = 0;
    int at_below = 0, at_on = 0;
    for (int i = 1; i <= 1200 && at_on == 0; ++i) {
        const Vec3 before = s.at(on);
        s.step();
        walked += level(before, s.at(on));
        if (at_below == 0 && s.creature(below).mode == Mode::Attack) at_below = i;
        if (s.creature(on).mode == Mode::Attack) at_on = i;
    }
    std::printf("    below attacks after %d steps, the one on the deck after %d, %.1f m walked, at height %.2f\n", at_below, at_on, static_cast<double>(walked), static_cast<double>(s.at(on).y - kFloor));
    JAGE_CHECK(at_below > 0 && at_below < 150 && at_on > at_below && walked > 20 && s.at(on).y < kFloor + 2);
}

// Acceptance: prey in a chunk that is not loaded: the creature walks to the mesh's edge and waits there with a partial path; once the
// chunk is active it goes on and attacks. Prey that hides sends it home.
JAGE_TEST(creatures, prey_beyond_the_loaded_chunks_is_reached_once_its_chunk_is_active) {
    const Pool pool;
    Server s;
    if (!s.start(32, 0)) return;
    (void)s.spawner(Vec3{100, kFloor, 16}, Spawner{1, 2, 2.5f, 3, 100, 100, 0, false});
    const std::vector<jage::ecs::Entity> all = s.spawned(1);
    JAGE_CHECK(!s.resident(150));
    const jage::ecs::Entity e = all[0], prey = s.prey(Vec3{150, kFloor, 16});
    for (int i = 0; i < 600; ++i) s.step();
    const nav::NavAgent waiting = s.agent(e);
    const float edge = s.at(e).x;
    std::printf("    chunk not loaded: state %d partial %d at x %.2f, mode %d\n", static_cast<int>(waiting.state), waiting.partial, static_cast<double>(edge), static_cast<int>(s.creature(e).mode));
    JAGE_CHECK(waiting.partial && waiting.state == nav::NavAgentState::Arrived && edge > 120 && edge < 128 && s.creature(e).mode == Mode::Chase);
    s.move_source(160);
    int steps = 0;
    for (; steps < 900 && s.creature(e).mode != Mode::Attack; ++steps) s.step();
    std::printf("    chunk active %d: attacks after %d steps at x %.2f\n", s.resident(150), steps, static_cast<double>(s.at(e).x));
    JAGE_CHECK(s.resident(150) && steps < 900 && apart(s.at(e), s.at(prey)) <= 3.01f);
    *static_cast<bool*>(s.world.get(prey, kPrey)) = true;
    for (steps = 0; steps < 1200 && s.creature(e).mode != Mode::Roam; ++steps) s.step();
    std::printf("    home after %d steps, %.2f m from its spawn point\n", steps, static_cast<double>(level(s.at(e), s.creature(e).home)));
    JAGE_CHECK(steps < 1200 && level(s.at(e), s.creature(e).home) <= 0.6f);
}

// Acceptance: without prey a creature roams about its spawn point; an afraid one runs from its prey and goes home when it is gone.
JAGE_TEST(creatures, a_creature_roams_about_its_spawn_point_and_flees_when_afraid) {
    const Pool pool;
    Server s;
    if (!s.start(64)) return;
    (void)s.spawner(Vec3{32, kFloor, 32}, Spawner{1, 2, 2.5f, 3, 8, 60, 10, false});
    const std::vector<jage::ecs::Entity> all = s.spawned(1);
    const jage::ecs::Entity e = all[0];
    float furthest = 0, walked = 0;
    for (int i = 0; i < 900; ++i) {
        const Vec3 before = s.at(e);
        s.step();
        walked += level(before, s.at(e));
        furthest = std::max(furthest, level(s.at(e), s.creature(e).home));
    }
    const std::uint32_t roams = s.creature(e).roams;
    std::printf("    %u goals in 30 s, %.1f m walked, at most %.2f m from its spawn point\n", roams, static_cast<double>(walked), static_cast<double>(furthest));
    JAGE_CHECK(roams >= 3 && walked > 10 && furthest <= 10.01f);
    s.creature(e).afraid = true;
    const Vec3 here = s.at(e);
    const jage::ecs::Entity prey = s.prey(Vec3{here.x + 4, here.y, here.z});
    int steps = 0;
    for (; steps < 300 && apart(s.at(e), s.at(prey)) < 8; ++steps) s.step();
    std::printf("    flees: %.2f m from the threat after %d steps, mode %d\n", static_cast<double>(apart(s.at(e), s.at(prey))), steps, static_cast<int>(s.creature(e).mode));
    JAGE_CHECK(steps < 300);
    *static_cast<bool*>(s.world.get(prey, kPrey)) = true;
    for (steps = 0; steps < 900 && s.creature(e).mode != Mode::Roam; ++steps) s.step();
    JAGE_CHECK(steps < 900);
}

// Acceptance: bodies placed in an area stand on the ground the sky sees, never under the deck, apart from each other, where a walk leads
// to the middle.
JAGE_TEST(creatures, bodies_in_an_area_stand_on_the_highest_ground) {
    const Pool pool;
    Server s;
    if (!s.start(64)) return;
    for (int i = 0; i < 10; ++i) s.step();
    const jage::test::TempDir dir("navigation-areas");
    const std::string out = dir.child("out");
    char world[24], sim[24];
    JageSim* handle = script::bind(*s.sim);
    std::snprintf(world, sizeof world, "%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(script::handle(s.world))));
    std::snprintf(sim, sizeof sim, "%llx", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(handle)));
    std::string argument;
    for (const std::string& part : {std::string(world), std::string(sim), out, std::string("24,100,32"), std::string("0.9"), std::string("1"), std::string("yard area 30 2 3 0 100 0 86,0,36 122,0,36 122,0,60 86,0,60")}) argument += part + '\0';
    argument.pop_back();
    std::int32_t result = -1;
    std::string error, text;
    JAGE_CHECK(script::clr_call(script::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "NavAreas", argument, result, error) && result == 0);
    script::unbind(handle);
    JAGE_CHECK(jage::platform::read_text(out, text));
    const std::vector<jage::ecs::Entity> all = s.creatures();
    float least = 1e9f;
    std::uint32_t on_deck = 0, under = 0, places = 0;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const Vec3 at = s.at(all[i]);
        const bool deck = at.x > 100 && at.x < 116 && at.z > 42 && at.z < 54;
        on_deck += deck && at.y > kFloor + 3.9f ? 1u : 0u;
        under += deck && at.y < kFloor + 3.9f ? 1u : 0u;
        places += at.x >= 86 && at.x <= 122 && at.z >= 36 && at.z <= 60 ? 1u : 0u;
        for (std::size_t k = i + 1; k < all.size(); ++k) least = std::min(least, level(at, s.at(all[k])));
    }
    std::printf("    %s    %zu bodies, %u on the deck, %u under it, nearest pair %.2f m\n", text.substr(0, text.find('\n') + 1).c_str(), all.size(), on_deck, under, static_cast<double>(least));
    JAGE_CHECK(all.size() == 30 && places == 30 && on_deck > 0 && under == 0 && least >= 0.8f);
}
