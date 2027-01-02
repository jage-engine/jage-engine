#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/plane.hpp"
#include "jage/physics/project_tilesets.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

// No renderer is linked here: what these worlds stream is what a dedicated server streams.
namespace {
namespace p = jage::physics;
namespace e = jage::ecs;
namespace sc = jage::scene;
using sc::Transform;
constexpr float tick = 1.0f / 60;

struct Jobs {
    Jobs() { if (!jage::jobs::started()) { jage::jobs::start(2); own = true; } }
    ~Jobs() { if (own) jage::jobs::stop(); }
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;
    bool own = false;
};

// A floor of solid cells whose top is y = 0, over the blocks `from` to `to` along x.
e::Entity floor_layer(e::World& w, int from, int to) {
    const auto layer = w.create<p::TileLayer2D>();
    const auto rule = w.create<p::TileRule2D>();
    w.get<p::TileRule2D>(rule)->symbol = jage::schema::intern("x");
    w.get<p::TileRule2D>(rule)->sprite.id = 77;
    w.get<p::TileRule2D>(rule)->solid = true;
    JAGE_CHECK(e::set_parent(w, rule, layer));
    for (int x = from; x <= to; ++x) {
        const auto page = w.create<p::TileChunk2D>();
        *w.get<p::TileChunk2D>(page) = {x, -1, jage::schema::intern(std::string(256, 'x'))};
        JAGE_CHECK(e::set_parent(w, page, layer));
    }
    return layer;
}

e::Entity player(e::World& w, float x) {
    const auto hero = w.create<Transform, p::CharacterMotor, p::Body2D, p::TileFocus2D>();
    w.get<Transform>(hero)->position = {x, 0.02f, 3};
    return hero;
}

// Steps the world and the characters; false when one of them left the ground after the first ten steps.
bool walk(jage::sim::Simulation& sim, const std::vector<e::Entity>& heroes, int steps, float stick) {
    bool stood = true;
    e::World& w = sim.world();
    for (int i = 0; i < steps; ++i) {
        stood = sim.step_once() == 1 && stood;
        for (const auto hero : heroes) {
            p::MotorInput input;
            input.x = stick;
            stood = p::motor_step(w, hero, input, tick) && stood;
            const auto& motor = *w.get_read<p::CharacterMotor>(hero);
            if (i >= 10 && (!motor.grounded || std::fabs(w.get_read<Transform>(hero)->position.y) > 0.05f)) stood = false;
        }
    }
    return stood;
}

// The origin at `y` metres east, as geo-origin moves it: every root but a template's in the new frame before the step.
void move_origin(e::World& w, e::Entity origin, double y) {
    sc::OriginWatch watch(w);
    (void)watch.moved();
    w.get<sc::SceneOrigin>(origin)->ecef = {6378137.0, y, 0};
    JAGE_CHECK(watch.moved());
    e::Query roots(w, e::QueryDesc{{e::type_id<Transform>()}, {e::type_id<e::Parent>(), e::type_id<sc::PrefabTemplate>()}, {}, {}, true});
    for (e::ChunkView& chunk : roots.chunks())
        for (Transform& t : chunk.get<Transform>()) {
            t.position = watch.map(t.position);
            t.rotation = watch.map_rotation(t.rotation);
        }
}

int zones(std::string_view name) {
    int n = 0;
    for (const auto capture = jage::core::capture(); const jage::core::Zone& z : capture.zones) n += z.name == name ? 1 : 0;
    return n;
}

JAGE_TEST(tiles, a_planar_character_walks_over_a_tile_layer_without_a_renderer) {
    const Jobs jobs;
    e::World w;
    (void)floor_layer(w, -2, 4);
    const auto hero = player(w, 8);
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(walk(sim, {hero}, 300, 1));
    const float x = w.get_read<Transform>(hero)->position.x;
    std::printf("    walked to x %.3f, %u static bodies\n", static_cast<double>(x), p::stats(w).statics);
    JAGE_CHECK(x > 24 && p::stats(w).statics == 3);
    p::Hit hit;
    JAGE_CHECK(p::raycast_2d(w, {x + 1, 2}, {0, -1}, 4, hit) && std::fabs(hit.distance - 2) < 0.001f);
}

JAGE_TEST(tiles, two_players_far_apart_keep_the_ground_under_both) {
    const Jobs jobs;
    e::World w;
    const auto layer = floor_layer(w, -2, 60);
    const auto near_hero = player(w, 8), far_hero = player(w, 648);
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(walk(sim, {near_hero, far_hero}, 60, 0) && p::stats(w).statics == 6);
    // a focus of another layer holds nothing of this one, and a disabled one nothing at all
    w.get<p::TileFocus2D>(far_hero)->layer.id = w.create<p::TileLayer2D>().id();
    JAGE_CHECK(sim.step_once() == 1 && p::stats(w).statics == 3);
    w.get<p::TileFocus2D>(far_hero)->layer.id = layer.id();
    JAGE_CHECK(sim.step_once() == 1 && p::stats(w).statics == 6);
    w.set_enabled(far_hero, false);
    JAGE_CHECK(sim.step_once() == 1 && p::stats(w).statics == 3);
}

JAGE_TEST(tiles, a_character_stays_on_the_ground_when_the_scene_origin_moves) {
    const Jobs jobs;
    e::World w;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
    (void)floor_layer(w, 120, 135);
    const auto hero = player(w, 2008);
    jage::sim::Simulation sim(w, 60);
    JAGE_CHECK(walk(sim, {hero}, 30, 0));
    move_origin(w, origin, 2000);
    JAGE_CHECK(std::fabs(w.get_read<Transform>(hero)->position.x - 8) < 0.01f);
    // on over a block border: the blocks that load now are placed in the new frame
    JAGE_CHECK(walk(sim, {hero}, 300, 1));
    const float x = w.get_read<Transform>(hero)->position.x;
    p::Hit hit;
    JAGE_CHECK(x > 24 && p::stats(w).statics == 3 && p::raycast_2d(w, {36, 2}, {0, -1}, 4, hit) && std::fabs(hit.distance - 2) < 0.05f);
    // an origin nobody authored a frame for is named, and the ground stays
    w.get<sc::SceneOrigin>(origin)->frame_ecef = {};
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(!p::stream_tiles(w, stats, error) && error.find("frame_ecef") != std::string::npos && stats.unloaded == 0);
}

JAGE_TEST(tiles, a_step_without_a_change_plans_nothing) {
    const Jobs jobs;
    e::World w;
    const auto layer = floor_layer(w, -2, 6);
    const auto focus = w.create<Transform, p::TileFocus2D>();
    jage::sim::Simulation sim(w, 60);
    const auto plans = [&] {
        jage::core::reset();
        JAGE_CHECK(sim.step_once() == 1 && zones("tiles.update") == 1);
        return zones("tiles.plan");
    };
    JAGE_CHECK(plans() == 1 && plans() == 0 && plans() == 0);
    w.get<Transform>(focus)->position.x = 15;  // the same block
    const auto parent = w.create<Transform>(), child = w.create<Transform>();
    JAGE_CHECK(e::set_parent(w, child, parent) && plans() == 0);
    w.get<Transform>(focus)->position.x = 17;
    JAGE_CHECK(plans() == 1 && plans() == 0);
    p::TileStats first, again;
    std::string error;
    p::TileStreamer tiles(w);
    JAGE_CHECK(tiles.update(first, error) && first.planned == 1 && first.resident == 3 && first.loaded == 0 && first.unloaded == 0 && first.sprites == 0);
    JAGE_CHECK(tiles.update(again, error) && again.planned == 0 && again.hash == first.hash && again.resident == 3 && again.sources == first.sources);
    // a rule, a page, the layer and a chunk somebody destroyed are changes
    const auto rule = e::Entity::from_id(e::children_of(w, layer)[0].id), page = e::Entity::from_id(e::children_of(w, layer)[3].id);
    w.get<p::TileRule2D>(rule)->mask = 255;
    JAGE_CHECK(!tiles.update(again, error) && !error.empty() && again.unloaded == 0);
    const std::string held = error;
    JAGE_CHECK(!tiles.update(again, error) && again.planned == 0 && error == held);
    w.get<p::TileRule2D>(rule)->mask = 256;
    JAGE_CHECK(tiles.update(again, error) && again.planned == 1 && again.loaded == 0 && again.hash == first.hash);
    w.set_enabled(page, false);
    JAGE_CHECK(tiles.update(again, error) && again.planned == 1 && again.unloaded >= 1);
    w.set_enabled(page, true);
    JAGE_CHECK(tiles.update(again, error) && again.hash == first.hash);
    e::Query residents(w, e::QueryDesc{{e::type_id<p::TileResident2D>()}, {}, {}, {}, false});
    e::destroy_subtree(w, residents.chunks()[0].entities()[0]);
    JAGE_CHECK(tiles.update(again, error) && again.planned == 1 && again.loaded == 1 && again.hash == first.hash);
    w.destroy(layer);
    JAGE_CHECK(tiles.update(again, error) && again.unloaded == 3 && !tiles.wanted());
}

struct Template {
    e::Entity root{}, part{};
};
Template make_template(e::World& w, float height) {
    const Template t{w.create<Transform, sc::PrefabTemplate>(), w.create<Transform, sc::PrefabTemplate>()};
    JAGE_CHECK(e::set_parent(w, t.part, t.root));
    w.get<Transform>(t.part)->position.y = height;
    w.set_enabled(t.root, false);
    w.set_enabled(t.part, false);
    return t;
}

// Bug: the copies in standing blocks kept the old values of an edited template until their block left the window.
JAGE_TEST(tiles, an_edited_template_is_built_anew_in_the_blocks_that_use_it) {
    const Jobs jobs;
    e::World w;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
    const Template crate = make_template(w, 1), lamp = make_template(w, 2);
    const auto layer = w.create<p::TileLayer2D>();
    const auto rule = [&](const char* symbol, e::Entity prefab) {
        const auto entity = w.create<p::TileRule2D>();
        w.get<p::TileRule2D>(entity)->symbol = jage::schema::intern(symbol);
        w.get<p::TileRule2D>(entity)->prefab.id = prefab.id();
        JAGE_CHECK(e::set_parent(w, entity, layer));
    };
    rule("c", crate.root);
    rule("l", lamp.root);
    const std::array<std::string, 3> cells{"c.", "l.", "cl"};
    for (int x = -1; x <= 1; ++x) {
        const auto page = w.create<p::TileChunk2D>();
        *w.get<p::TileChunk2D>(page) = {x, 0, jage::schema::intern(cells[static_cast<std::size_t>(x + 1)] + std::string(254, '.'))};
        JAGE_CHECK(e::set_parent(w, page, layer));
    }
    const auto blocks = [&] {
        std::array<e::Entity, 3> out{};
        e::Query residents(w, e::QueryDesc{{e::type_id<p::TileResident2D>()}, {}, {}, {}, false});
        for (const e::ChunkView& chunk : residents.chunks())
            for (std::uint32_t i = 0; i < chunk.count; ++i) out[static_cast<std::size_t>(chunk.get_read<p::TileResident2D>()[i].x + 1)] = chunk.entities()[i];
        return out;
    };
    const auto height = [&](e::Entity block) {  // of the part in the block's first copy
        const auto copies = e::children_of(w, block);
        const auto parts = copies.empty() ? copies : e::children_of(w, e::Entity::from_id(copies[0].id));
        return parts.empty() ? -1.0f : w.get_read<Transform>(e::Entity::from_id(parts[0].id))->position.y;
    };
    jage::sim::Simulation sim(w, 60);
    const auto plans = [&] {
        jage::core::reset();
        JAGE_CHECK(sim.step_once() == 1);
        return zones("tiles.plan");
    };
    JAGE_CHECK(plans() == 1);
    const auto first = blocks();
    JAGE_CHECK(height(first[0]) == 1 && height(first[1]) == 2 && height(first[2]) == 1);
    JAGE_CHECK(plans() == 0 && plans() == 0 && blocks() == first);
    w.get<Transform>(crate.part)->position.y = 3;
    JAGE_CHECK(plans() == 1);
    const auto second = blocks();
    JAGE_CHECK(second[0] != first[0] && second[1] == first[1] && second[2] != first[2]);
    JAGE_CHECK(height(second[0]) == 3 && height(second[1]) == 2 && height(second[2]) == 3);
    JAGE_CHECK(plans() == 0 && blocks() == second);
    // a new component is an edit, and so is a new part
    JAGE_CHECK(w.add(lamp.root, e::type_id<sc::EntityName>()) && plans() == 1);
    const auto third = blocks();
    JAGE_CHECK(third[0] == second[0] && third[1] != second[1] && third[2] != second[2]);
    const Template more = make_template(w, 4);
    JAGE_CHECK(e::set_parent(w, more.root, crate.root) && plans() == 1);
    const auto fourth = blocks();
    JAGE_CHECK(fourth[0] != third[0] && fourth[1] == third[1] && fourth[2] != third[2]);
    // a step without a change reads no template, and a write of the same values builds nothing
    p::TileStreamer tiles(w);
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(tiles.update(stats, error) && stats.templates == 2 && stats.loaded == 0 && stats.unloaded == 0);
    JAGE_CHECK(tiles.update(stats, error) && stats.templates == 0 && stats.planned == 0 && stats.blocks == 0);
    w.get<Transform>(crate.part)->position.y = 3;
    JAGE_CHECK(tiles.update(stats, error) && stats.templates == 2 && stats.planned == 0 && blocks() == fourth);
    // an origin's move writes no template and is no edit
    move_origin(w, origin, 2000);
    JAGE_CHECK(tiles.update(stats, error) && stats.templates == 0 && stats.loaded == 0 && stats.unloaded == 0 && blocks() == fourth);
    // a template's root written in the step of a move is one
    move_origin(w, origin, 1000);
    w.get<Transform>(lamp.root)->position.z = 2;
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 2 && stats.unloaded == 2 && blocks()[0] == fourth[0]);
    w.get<Transform>(lamp.root)->position.z = 0;
    move_origin(w, origin, 2000);
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 2 && stats.unloaded == 2 && blocks()[0] == fourth[0]);
    w.get<Transform>(lamp.part)->position.y = 5;
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 2 && stats.unloaded == 2 && blocks()[0] == fourth[0] && height(blocks()[1]) == 5);
    // its copies stand in their cells, whoever built them after the move
    const auto in_cell = [&](e::Entity block) {
        const auto copies = e::children_of(w, block);
        if (copies.empty()) return false;
        const jage::schema::Vec3 at = w.get_read<Transform>(e::Entity::from_id(copies[0].id))->position;
        return std::fabs(at.x - 0.5f) < 0.001f && std::fabs(at.y - 0.5f) < 0.001f && std::fabs(at.z) < 0.001f;
    };
    JAGE_CHECK(in_cell(blocks()[1]) && in_cell(blocks()[2]));
    w.get<p::TileLayer2D>(layer)->center.x = 1000;
    JAGE_CHECK(tiles.update(stats, error) && stats.resident == 0);
    w.get<p::TileLayer2D>(layer)->center.x = 0;
    p::TileStreamer late(w);
    JAGE_CHECK(late.update(stats, error) && stats.loaded == 3 && in_cell(blocks()[0]) && in_cell(blocks()[1]) && in_cell(blocks()[2]));
}

// One page at block 0 whose first cell names `prefab`; true when the one block's first copy stands in that cell after an update of a new streamer.
bool copy_stands_in_its_cell(e::World& w, e::Entity prefab) {
    const auto layer = w.create<p::TileLayer2D>();
    const auto rule = w.create<p::TileRule2D>();
    w.get<p::TileRule2D>(rule)->symbol = jage::schema::intern("c");
    w.get<p::TileRule2D>(rule)->prefab.id = prefab.id();
    JAGE_CHECK(e::set_parent(w, rule, layer));
    const auto page = w.create<p::TileChunk2D>();
    *w.get<p::TileChunk2D>(page) = {0, 0, jage::schema::intern("c" + std::string(255, '.'))};
    JAGE_CHECK(e::set_parent(w, page, layer));
    p::TileStreamer tiles(w);
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 1);
    e::Entity block{};
    e::Query residents(w, e::QueryDesc{{e::type_id<p::TileResident2D>()}, {}, {}, {}, false});
    for (const e::ChunkView& chunk : residents.chunks())
        if (chunk.count != 0) block = chunk.entities()[0];
    if (!block.valid()) return false;
    const auto copies = e::children_of(w, block);
    if (copies.empty()) return false;
    const jage::schema::Vec3 at = w.get_read<Transform>(e::Entity::from_id(copies[0].id))->position;
    std::printf("    the copy stands at %.3f %.3f %.3f in its block\n", static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z));
    return std::fabs(at.x - 0.5f) < 0.001f && std::fabs(at.y - 0.5f) < 0.001f && std::fabs(at.z) < 0.001f;
}

// Bug: a template made after the origin's move was mapped back as if the move had written its place, and its copies stood off by the move.
JAGE_TEST(tiles, a_template_made_after_the_origins_move_is_copied_into_its_cell) {
    const Jobs jobs;
    e::World w;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
    move_origin(w, origin, 2000);
    const Template crate = make_template(w, 1);
    JAGE_CHECK(copy_stands_in_its_cell(w, crate.root));
}

// Bug: a template below a parent, which no move of the origin writes, was mapped back all the same when it was first read after the move.
JAGE_TEST(tiles, a_template_below_a_parent_is_copied_into_its_cell_after_the_origins_move) {
    const Jobs jobs;
    e::World w;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->ecef = w.get<sc::SceneOrigin>(origin)->frame_ecef = {6378137.0, 0, 0};
    const Template crate = make_template(w, 1);
    const auto shelf = w.create<Transform>();
    JAGE_CHECK(e::set_parent(w, crate.root, shelf));
    move_origin(w, origin, 2000);
    JAGE_CHECK(copy_stands_in_its_cell(w, crate.root));
}

// Bug: a tile layer in a Flat world refused every scene origin, for a Flat world authors no frame.
JAGE_TEST(tiles, a_layer_in_a_flat_world_stands_where_it_was_authored_when_the_origin_moves) {
    const Jobs jobs;
    e::World w;
    const auto origin = w.create<sc::SceneOrigin>();
    w.get<sc::SceneOrigin>(origin)->space = sc::WorldSpace::Flat;
    const auto layer = floor_layer(w, 120, 130);
    w.get<p::TileLayer2D>(layer)->center = {2008, 0};
    const auto place = [&](int x) {
        e::Query residents(w, e::QueryDesc{{e::type_id<p::TileResident2D>()}, {}, {}, {}, false});
        for (const e::ChunkView& chunk : residents.chunks())
            for (std::uint32_t i = 0; i < chunk.count; ++i)
                if (chunk.get_read<p::TileResident2D>()[i].x == x) return w.get_read<Transform>(chunk.entities()[i])->position.x;
        return -1.0f;
    };
    p::TileStreamer tiles(w);
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 3 && place(125) == 2000);
    w.get<sc::SceneOrigin>(origin)->ecef = {1900, 0, 0};
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 0 && stats.unloaded == 0 && place(125) == 100 && place(126) == 116);
}

// Bug: a player over a block border made the step read every resident block of the layer again, for all players.
JAGE_TEST(tiles, a_player_over_a_block_border_plans_only_the_blocks_that_come) {
    const Jobs jobs;
    e::World w;
    const auto layer = floor_layer(w, -1, 64 * 8);
    for (int x = -1; x <= 64 * 8; ++x)
        for (const int y : {0, 1}) {
            const auto page = w.create<p::TileChunk2D>();
            *w.get<p::TileChunk2D>(page) = {x, y, jage::schema::intern(std::string(256, 'x'))};
            JAGE_CHECK(e::set_parent(w, page, layer));
        }
    std::vector<e::Entity> focuses;
    for (int i = 0; i < 64; ++i) {
        focuses.push_back(w.create<Transform, p::TileFocus2D>());
        w.get<Transform>(focuses.back())->position = {static_cast<float>(i) * 128 + 8, 8, 0};
    }
    p::TileStreamer tiles(w);
    p::TileStats stats, whole;
    std::string error;
    const auto timed = [&](p::TileStats& into) {
        const auto start = jage::platform::monotonic_ns();
        JAGE_CHECK(tiles.update(into, error));
        return static_cast<double>(jage::platform::monotonic_ns() - start) / 1000;
    };
    const double first = timed(stats);
    JAGE_CHECK(stats.blocks == 576 && stats.loaded == 576);
    const double still = timed(stats);
    JAGE_CHECK(stats.planned == 0 && stats.blocks == 0);
    std::vector<double> border, all;
    for (int i = 0; i < 64; ++i) {
        w.get<Transform>(focuses[static_cast<std::size_t>(i)])->position.x += 16;
        border.push_back(timed(stats));
        JAGE_CHECK(stats.planned == 1 && stats.blocks == 3 && stats.loaded == 3 && stats.unloaded == 3 && stats.resident == 576);
        if (i % 16 != 0) continue;  // four times
        // what a streamer that knows nothing reads from the same world is the same ground
        p::TileStreamer other(w);
        const auto start = jage::platform::monotonic_ns();
        JAGE_CHECK(other.update(whole, error) && whole.blocks == 576 && whole.loaded == 0 && whole.unloaded == 0 && whole.hash == stats.hash);
        all.push_back(static_cast<double>(jage::platform::monotonic_ns() - start) / 1000);
    }
    std::sort(border.begin(), border.end());
    std::sort(all.begin(), all.end());
    std::printf("    64 players, 576 blocks: first %.0f us, still %.0f us, one over a border %.0f us (at most %.0f), everything read again %.0f us\n", first, still, border[32], border[63], all[1]);
    // a page changed: of the nine blocks that read it six stand, the row below it has none
    const auto pages = e::children_of(w, layer);
    w.get<p::TileChunk2D>(e::Entity::from_id(pages[1 + 2].id))->cells = jage::schema::intern(std::string(255, 'x') + ".");
    JAGE_CHECK(tiles.update(stats, error) && stats.planned == 1 && stats.blocks == 6);
    p::TileStreamer other(w);
    JAGE_CHECK(other.update(whole, error) && whole.loaded == 0 && whole.unloaded == 0 && whole.hash == stats.hash);
}

// Bug: one player without a finite position, or one page that does not read, stopped the ground of everybody.
JAGE_TEST(tiles, a_focus_or_a_page_that_does_not_read_is_named_and_the_rest_streams_on) {
    const Jobs jobs;
    e::World w;
    const auto layer = floor_layer(w, -2, 60);
    const auto lost = w.create<Transform, p::TileFocus2D>(), good = w.create<Transform, p::TileFocus2D>();
    w.get<Transform>(good)->position.x = 648;
    p::TileStreamer tiles(w);
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(tiles.update(stats, error) && stats.resident == 6);
    w.get<Transform>(lost)->position.x = std::numeric_limits<float>::quiet_NaN();
    w.get<Transform>(good)->position.x = 664;
    JAGE_CHECK(!tiles.update(stats, error) && error.find("entity " + std::to_string(lost.index)) != std::string::npos);
    JAGE_CHECK(stats.loaded == 1 && stats.resident == 3);
    // nobody left who stands anywhere: what is there stays
    w.set_enabled(good, false);
    JAGE_CHECK(!tiles.update(stats, error) && stats.unloaded == 0 && stats.resident == 3);
    w.set_enabled(good, true);
    w.get<Transform>(lost)->position.x = 0;
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 3 && stats.unloaded == 0 && stats.resident == 6);
    // the page under the good one breaks: its block stays, the next ones come
    const auto page = e::Entity::from_id(e::children_of(w, layer)[1 + 2 + 41].id);
    JAGE_CHECK(w.get_read<p::TileChunk2D>(page)->x == 41);
    w.get<p::TileChunk2D>(page)->cells = jage::schema::intern("short");
    JAGE_CHECK(!tiles.update(stats, error) && error.find("41, -1") != std::string::npos && stats.unloaded == 0 && stats.resident == 6);
    w.get<Transform>(good)->position.x = 680;
    JAGE_CHECK(!tiles.update(stats, error) && stats.loaded == 1 && stats.unloaded == 1 && stats.resident == 6);
    w.get<p::TileChunk2D>(page)->cells = jage::schema::intern(std::string(256, 'x'));
    JAGE_CHECK(tiles.update(stats, error) && stats.loaded == 0 && stats.unloaded == 0 && stats.resident == 6);
}

// Prefab instance overriding TileLayer2D/tileset to a scene rule library keeps its rules after load and expansion.
JAGE_TEST(tiles, prefab_override_tile_layer_v1_tileset_keeps_its_rules) {
    const Jobs jobs;
    namespace pl = jage::platform;
    const jage::test::TempDir dir("tile-prefab-ov");
    const std::string pdir = pl::join(dir.path(), "prefabs/layer");
    const std::string sdir = pl::join(dir.path(), "scenes/main");
    JAGE_CHECK(pl::create_directories(pl::join(pdir, "objects")) && pl::create_directories(pl::join(sdir, "objects")));
    // Save a genuine v1 prefab (TileLayer2D without $v) and scene with a v1 TileLayer2D/tileset override.
    JAGE_CHECK(pl::write_text(pl::join(pdir, "scene.json"), R"({"format":"jage-scene","version":5,"name":"layer","kind":"prefab","singletons":{},"objects":["aaaaab"],"next_id":3})"));
    JAGE_CHECK(pl::write_text(pl::join(pdir, "objects/aaaaab.json"),
        R"({"id":"aaaaab","stable":"1000000000000001","name":"LayerPrefab","components":{"TileLayer2D":{"radius":0}},"children":[{"id":"aaaaac","stable":"1000000000000002","name":"Chunk","components":{"TileChunk2D":{"x":0,"y":0,"cells":")" +
        std::string(16, 'x') + std::string(240, '.') + R"("}},"children":[]}]})"));
    JAGE_CHECK(pl::write_text(pl::join(sdir, "scene.json"), R"({"format":"jage-scene","version":5,"name":"main","kind":"scene","singletons":{},"objects":["aaaaab","aaaaad"],"next_id":5})"));
    JAGE_CHECK(pl::write_text(pl::join(sdir, "objects/aaaaab.json"),
        R"({"id":"aaaaab","stable":"2000000000000001","name":"Rules","components":{},"children":[{"id":"aaaaac","stable":"2000000000000002","name":"SolidX","components":{"TileRule2D":{"symbol":"x","mask":256,"solid":true}},"children":[]}]})"));
    JAGE_CHECK(pl::write_text(pl::join(sdir, "objects/aaaaad.json"),
        R"({"id":"aaaaad","stable":"2000000000000004","name":"Instance","prefab":{"path":"prefabs/layer","overrides":{"TileLayer2D/tileset":"aaaaab"}},"components":{},"children":[]})"));

    sc::Document prefab, scene, expanded;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(prefab.load(pdir, issues) && scene.load(sdir, issues));
    JAGE_CHECK(sc::expand_prefabs(scene, [&](std::string_view path) { return path == "prefabs/layer" ? &prefab : nullptr; }, expanded, issues));
    e::World w;
    const sc::Instantiated made = sc::instantiate(expanded, w);
    JAGE_CHECK(!made.order.empty());
    p::TileStats stats;
    std::string error;
    JAGE_CHECK(p::stream_tiles(w, stats, error) && error.empty() && stats.resident == 1 && stats.boxes == 1);
    p::sync(w);
    p::Hit hit;
    JAGE_CHECK(p::raycast_2d(w, {4.5f, 3.0f}, {0, -1}, 4.0f, hit) && std::fabs(hit.distance - 2.0f) < 0.01f);
    p::release(w);
}

// Tileset prefab tiles instantiate with composed rotation and turned offset, preview in Edit Mode, and a broken prefab leaves the floor intact.
JAGE_TEST(tiles, tileset_prefab_tiles_instantiate_turned_and_broken_prefab_keeps_floor) {
    const Jobs jobs;
    namespace j = jage::core::json;
    namespace pl = jage::platform;
    const jage::test::TempDir dir("tile-prefab");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "TilePrefab", error));
    sc::Project proj;
    JAGE_CHECK(proj.open(dir.path(), error));
    JAGE_CHECK(proj.add_document("lamp", "prefab", false, false, &error));
    {
        sc::Document lamp;
        lamp.set_name("lamp");
        lamp.set_prefab(true);
        sc::Entity& root = lamp.create("Lamp", {});
        // Offset (0.25, 0) and 45-degree Z rotation to verify both offset rotation and rotation composition.
        constexpr double s = 0.3826834323650898, c = 0.9238795325112867;
        root.components["Transform"] = j::Value(j::Object{
            {"position", j::Value(j::Array{j::Value(0.25), j::Value(0.0), j::Value(0.0)})},
            {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(s), j::Value(c)})},
            {"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})},
        });
        root.components["SpriteRenderer"] = j::Value(j::Object{{"sprite", j::Value("0000000000000077")}});
        std::vector<sc::Issue> iss;
        JAGE_CHECK(lamp.save(pl::join(dir.path(), "prefabs/lamp"), iss));
    }
    JAGE_CHECK(proj.save(error));

    p::TileSetData ts;
    ts.name = "mix";
    p::TileDef floor_td;
    floor_td.id = 1;
    floor_td.name = "floor";
    floor_td.solid = true;
    floor_td.shape.kind = p::TileShapeKind::Full;
    p::TileDef lamp_td;
    lamp_td.id = 2;
    lamp_td.name = "lamp";
    lamp_td.prefab_path = "prefabs/lamp";
    p::TileDef broken_td;
    broken_td.id = 3;
    broken_td.name = "broken";
    broken_td.prefab_path = "prefabs/missing_one";
    ts.tiles = {floor_td, lamp_td, broken_td};
    p::resolve_tileset_prefabs(proj, ts);
    JAGE_CHECK(ts.tiles[1].prefab_doc != nullptr && ts.tiles[1].prefab_preview_sprite == 0x77ull && !ts.tiles[2].prefab_error.empty());

    constexpr std::uint64_t kSetId = 0x1122334455667788ull;
    p::bind_tileset(kSetId, std::make_shared<const p::TileSetData>(ts));

    e::World w;
    const auto layer = w.create<p::TileLayer2D>();
    w.get<p::TileLayer2D>(layer)->tile_set.id = kSetId;
    w.get<p::TileLayer2D>(layer)->radius = 0;
    const auto ch = w.create<p::TileChunk2D>();
    auto& tc = *w.get<p::TileChunk2D>(ch);
    tc.x = 0;
    tc.y = 0;
    p::TileBlockCells cells{};
    for (int x = 0; x < 16; ++x) cells[static_cast<std::size_t>(x)] = p::pack_tile_cell(1, 0);
    cells[16 + 2] = p::pack_tile_cell(2, 1);  // turned 90 deg CCW
    cells[16 + 5] = p::pack_tile_cell(3, 0);  // broken prefab
    for (int r = 0; r < 16; ++r) {
        tc.rows.push_back(jage::schema::intern(p::encode_tile_row(std::span<const std::uint16_t, 16>(cells.data() + static_cast<std::size_t>(r * 16), 16))));
    }
    JAGE_CHECK(e::set_parent(w, ch, layer));

    p::TileStats stats;
    p::TileStreamer streamer(w);
    const bool ok = streamer.update(stats, error);
    // Reports the missing prefab while keeping the floor and valid prefab instance alive.
    JAGE_CHECK(!ok && error.find("missing_one") != std::string::npos);
    JAGE_CHECK(stats.resident == 1 && stats.boxes == 1 && stats.instances == 1);
    p::sync(w);
    p::Hit hit;
    JAGE_CHECK(p::raycast_2d(w, {4.5f, 3.0f}, {0, -1}, 4.0f, hit) && std::fabs(hit.distance - 2.0f) < 0.01f);
    // Verify turned prefab offset (0.25, 0) rotated 90 deg CCW -> (0, 0.25) at cell (2,1) center (2.5, 1.5), and composed 45+90=135 deg rotation.
    bool found_lamp = false;
    e::Query trs(w, e::QueryDesc{{e::type_id<Transform>(), e::type_id<e::Parent>()}, {}, {}, {}, false});
    for (const e::ChunkView& chunk : trs.chunks()) {
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const e::Entity ent = chunk.entities()[i];
            if (w.has<p::Collider>(ent)) continue;
            const Transform& t = chunk.get_read<Transform>()[i];
            if (std::fabs(t.position.x - 2.5f) < 0.02f && std::fabs(t.position.y - 1.75f) < 0.02f) {
                // sin(67.5 deg) ~= 0.9239, cos(67.5 deg) ~= 0.3827
                JAGE_CHECK(std::fabs(std::fabs(t.rotation.z) - 0.9238795f) < 0.01f && std::fabs(std::fabs(t.rotation.w) - 0.3826834f) < 0.01f);
                found_lamp = true;
            }
        }
    }
    JAGE_CHECK(found_lamp);
    p::release(w);
    p::unbind_tileset(kSetId);
}

// An unknown tile id in a chunk skips only that cell, keeps valid cells colliding, and reports the unknown id.
JAGE_TEST(tiles, unknown_tile_id_skips_only_that_cell_and_reports_it) {
    const Jobs jobs;
    p::TileSetData ts;
    ts.name = "small";
    p::TileDef td;
    td.id = 1;
    td.name = "ground";
    td.solid = true;
    td.shape.kind = p::TileShapeKind::Full;
    ts.tiles.push_back(td);
    constexpr std::uint64_t kSetId = 0x2233445566778899ull;
    p::bind_tileset(kSetId, std::make_shared<const p::TileSetData>(ts));

    e::World w;
    const auto layer = w.create<p::TileLayer2D>();
    w.get<p::TileLayer2D>(layer)->tile_set.id = kSetId;
    w.get<p::TileLayer2D>(layer)->radius = 0;
    const auto ch = w.create<p::TileChunk2D>();
    auto& tc = *w.get<p::TileChunk2D>(ch);
    tc.rows.push_back(jage::schema::intern("1 1 1 1 42 1 1 1 1 1 1 1 1 1 1 1"));
    for (int r = 1; r < 16; ++r) tc.rows.push_back(jage::schema::intern(". . . . . . . . . . . . . . . ."));
    JAGE_CHECK(e::set_parent(w, ch, layer));

    p::TileStats stats;
    std::string error;
    JAGE_CHECK(!p::stream_tiles(w, stats, error) && error.find("unknown tile id 42") != std::string::npos);
    JAGE_CHECK(stats.resident == 1 && stats.boxes == 2);
    p::sync(w);
    p::Hit hit;
    JAGE_CHECK(p::raycast_2d(w, {1.5f, 3.0f}, {0, -1}, 4.0f, hit) && std::fabs(hit.distance - 2.0f) < 0.01f);
    JAGE_CHECK(!p::raycast_2d(w, {4.5f, 3.0f}, {0, -1}, 4.0f, hit));
    p::release(w);
    p::unbind_tileset(kSetId);
}

// Chapter 11 example row syntax (<id>:<turn>, up to 8191) decodes cleanly; malformed stamps are refused.
JAGE_TEST(tiles, manual_11_example_row_decodes_and_malformed_stamps_and_rule_turns_work) {
    std::array<std::uint16_t, 16> row{};
    std::string err;
    JAGE_CHECK(p::decode_tile_row("1 1 5:3 . . . . . . . . . . . . 8191:7", row, err));
    JAGE_CHECK(p::tile_cell_id(row[2]) == 5 && p::tile_cell_turn(row[2]) == 3);
    JAGE_CHECK(p::tile_cell_id(row[15]) == 8191 && p::tile_cell_turn(row[15]) == 7);
    JAGE_CHECK(!p::decode_tile_row("5t3 . . . . . . . . . . . . . . .", row, err));
    // Malformed stamp is rejected instead of silently dropped.
    p::TileSetData parsed;
    JAGE_CHECK(!p::parse_tileset(R"({"format":"jage-tileset","version":1,"name":"s","columns":4,"tiles":[],"stamps":[{"name":"bad","width":2,"height":1,"cells":[[1,0]]}]})", parsed, err));
    JAGE_CHECK(!err.empty());
    // Changing TileRule2D.turn rebuilds the chunk.
    const Jobs jobs;
    e::World w;
    const auto layer = w.create<p::TileLayer2D>();
    w.get<p::TileLayer2D>(layer)->radius = 0;
    const auto r = w.create<p::TileRule2D>();
    w.get<p::TileRule2D>(r)->symbol = jage::schema::intern("x");
    w.get<p::TileRule2D>(r)->solid = true;
    JAGE_CHECK(e::set_parent(w, r, layer));
    const auto ch = w.create<p::TileChunk2D>();
    w.get<p::TileChunk2D>(ch)->cells = jage::schema::intern("x" + std::string(255, '.'));
    JAGE_CHECK(e::set_parent(w, ch, layer));
    p::TileStreamer st(w);
    p::TileStats stats;
    JAGE_CHECK(st.update(stats, err) && stats.loaded == 1);
    const std::uint64_t h0 = stats.hash;
    w.get<p::TileRule2D>(r)->turn = 2;
    JAGE_CHECK(st.update(stats, err) && stats.loaded == 1 && stats.hash != h0);
    p::release(w);
}

// Project tileset cache avoids repeated reads for unchanged manifests or missing ids, and project unload clears bound sets.
JAGE_TEST(tiles, project_tileset_cache_and_unload_isolation) {
    namespace pl = jage::platform;
    const jage::test::TempDir dir("ts-cache");
    const std::string p1 = pl::join(dir.path(), "P1"), p2 = pl::join(dir.path(), "P2");
    std::string err;
    JAGE_CHECK(sc::Project::create(p1, "P1", err) && sc::Project::create(p2, "P2", err));
    const std::string ts_rel = "tilesets/shared.tileset.json";
    constexpr std::uint64_t kId = 0xabcdef0123456789ull;
    const std::string man = R"({"version":1,"default_licence":"proprietary","entries":[{"id":"abcdef0123456789","path":"tilesets/shared.tileset.json","licence":"proprietary"}]})";
    JAGE_CHECK(pl::create_directories(pl::join(p1, "assets/tilesets")) && pl::create_directories(pl::join(p2, "assets/tilesets")));
    JAGE_CHECK(pl::write_text(pl::join(p1, "assets.manifest.json"), man) && pl::write_text(pl::join(p2, "assets.manifest.json"), man));
    JAGE_CHECK(pl::write_text(pl::join(p1, "assets/" + ts_rel), R"({"format":"jage-tileset","version":1,"name":"ok","columns":4,"tiles":[{"id":1,"name":"a","solid":true,"shape":"full","order":0}]})"));
    JAGE_CHECK(pl::write_text(pl::join(p2, "assets/" + ts_rel), "{broken json"));

    sc::Project proj1, proj2;
    JAGE_CHECK(proj1.open(p1, err) && proj2.open(p2, err));
    p::use_project_tilesets(proj1);
    JAGE_CHECK(p::tileset_bound(kId));
    const std::uint64_t reads_after_first = p::tileset_file_reads();
    // Second load on unchanged manifest and file reads nothing from disk.
    p::use_project_tilesets(proj1);
    JAGE_CHECK(p::tileset_file_reads() == reads_after_first);
    // Repeated lookup for a missing tileset id reads at most once.
    JAGE_CHECK(p::tileset_data(0xdeadbeef00000001ull) == nullptr);
    const std::uint64_t reads_after_miss = p::tileset_file_reads();
    JAGE_CHECK(p::tileset_data(0xdeadbeef00000001ull) == nullptr);
    JAGE_CHECK(p::tileset_file_reads() == reads_after_miss);
    // Loading P2 (whose tileset is broken) must NOT inherit P1's bound tileset.
    p::use_project_tilesets(proj2);
    JAGE_CHECK(!p::tileset_bound(kId));
    p::clear_bound_tilesets();
    p::set_tileset_binder({});
}

// Legacy v1 (TileRule2D + cells) and v2 (.tileset.json + rows) tile layers coexist cleanly in one world.
JAGE_TEST(tiles, legacy_v1_and_v2_layers_coexist_with_deterministic_contacts) {
    const Jobs jobs;
    p::TileSetData ts;
    ts.name = "coexist";
    p::TileDef ledge;
    ledge.id = 4;
    ledge.name = "ledge";
    ledge.solid = true;
    JAGE_CHECK(p::parse_tile_shape("half_top", ledge.shape));
    ts.tiles.push_back(ledge);
    constexpr std::uint64_t kSetId = 0x33445566778899aaull;
    p::bind_tileset(kSetId, std::make_shared<const p::TileSetData>(ts));

    e::World w;
    (void)floor_layer(w, -1, 1);  // legacy v1 floor top at y = 0
    const auto v2 = w.create<p::TileLayer2D>();
    w.get<p::TileLayer2D>(v2)->tile_set.id = kSetId;
    w.get<p::TileLayer2D>(v2)->origin = {0.0f, 0.0f};
    w.get<p::TileLayer2D>(v2)->radius = 0;
    const auto ch = w.create<p::TileChunk2D>();
    auto& tc = *w.get<p::TileChunk2D>(ch);
    tc.rows.push_back(jage::schema::intern(". . . . . . . . . . . . . . . ."));
    tc.rows.push_back(jage::schema::intern(". . 4 4 4 . . . . . . . . . . ."));
    for (int r = 2; r < 16; ++r) tc.rows.push_back(jage::schema::intern(". . . . . . . . . . . . . . . ."));
    JAGE_CHECK(e::set_parent(w, ch, v2));

    p::TileStats stats;
    std::string err;
    JAGE_CHECK(p::stream_tiles(w, stats, err) && stats.resident == 4);
    p::sync(w);
    p::Hit hit_v1, hit_v2;
    JAGE_CHECK(p::raycast_2d(w, {0.5f, 1.0f}, {0, -1}, 2.0f, hit_v1) && std::fabs(hit_v1.distance - 1.0f) < 0.01f);
    JAGE_CHECK(p::raycast_2d(w, {3.5f, 3.0f}, {0, -1}, 2.0f, hit_v2) && std::fabs(hit_v2.distance - 1.0f) < 0.01f);
    p::release(w);
    p::unbind_tileset(kSetId);
}

// Mirrored slope_bl (turn=4) + half_top ledge contacts are bit-identical across runs for a planar CharacterMotor.
JAGE_TEST(tiles, turned_slope_and_half_top_ledge_contacts_are_deterministic) {
    const Jobs jobs;
    p::TileSetData ts;
    ts.name = "ramp-ledge";
    p::TileDef turf, ledge, ramp;
    turf.id = 1; turf.solid = true; JAGE_CHECK(p::parse_tile_shape("full", turf.shape));
    ledge.id = 4; ledge.solid = true; JAGE_CHECK(p::parse_tile_shape("half_top", ledge.shape));
    ramp.id = 5; ramp.solid = true; JAGE_CHECK(p::parse_tile_shape("slope_bl", ramp.shape));
    ts.tiles = {turf, ledge, ramp};
    constexpr std::uint64_t kSetId = 0x445566778899aabfull;
    p::bind_tileset(kSetId, std::make_shared<const p::TileSetData>(ts));

    const auto run_once = [&](float& out_x, float& out_y) {
        e::World w;
        const auto layer = w.create<p::TileLayer2D>();
        w.get<p::TileLayer2D>(layer)->tile_set.id = kSetId;
        w.get<p::TileLayer2D>(layer)->radius = 0;
        const auto ch = w.create<p::TileChunk2D>();
        auto& tc = *w.get<p::TileChunk2D>(ch);
        tc.rows.push_back(jage::schema::intern("1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"));
        tc.rows.push_back(jage::schema::intern(". . . 5:4 1 1 4 4 4 4 . . . . . ."));
        for (int r = 2; r < 16; ++r) tc.rows.push_back(jage::schema::intern(". . . . . . . . . . . . . . . ."));
        JAGE_CHECK(e::set_parent(w, ch, layer));
        const auto hero = w.create<Transform, p::CharacterMotor, p::Body2D, p::TileFocus2D>();
        w.get<Transform>(hero)->position = {1.5f, 1.0f, 0.0f};
        w.get<p::CharacterMotor>(hero)->run_speed = 6.0f;
        w.get<p::CharacterMotor>(hero)->max_slope = 50.0f;
        jage::sim::Simulation sim(w, 60);
        for (int i = 0; i < 90; ++i) {
            JAGE_CHECK(sim.step_once() == 1);
            p::MotorInput in;
            in.x = 1.0f;
            JAGE_CHECK(p::motor_step(w, hero, in, tick));
        }
        const Transform t = *w.get_read<Transform>(hero);
        out_x = t.position.x;
        out_y = t.position.y;
        const std::uint64_t h = e::world_hash(w);
        p::release(w);
        return h;
    };

    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    const std::uint64_t h1 = run_once(x1, y1);
    const std::uint64_t h2 = run_once(x2, y2);
    std::printf("    slope+ledge: (%.3f, %.3f) vs (%.3f, %.3f)\n", static_cast<double>(x1), static_cast<double>(y1), static_cast<double>(x2), static_cast<double>(y2));
    JAGE_CHECK(x1 > 6.0f && std::fabs(y1 - 2.0f) < 0.05f);
    JAGE_CHECK(x1 == x2 && y1 == y2 && h1 == h2);
    p::unbind_tileset(kSetId);
}

}  // namespace
