#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/plane.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/player/tiles.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/package.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
using namespace jage;
using namespace jage::physics;
using scene::Transform;

ecs::Entity page(ecs::World& w, ecs::Entity layer, int x, int y, const std::string& cells) {
    const auto e = w.create<TileChunk2D>();
    *w.get<TileChunk2D>(e) = {x, y, schema::intern(cells)};
    JAGE_CHECK(ecs::set_parent(w, e, layer));
    return e;
}

ecs::Entity rule(ecs::World& w, ecs::Entity layer, const char* symbol, std::uint64_t sprite, bool solid) {
    const auto e = w.create<TileRule2D>();
    auto& r = *w.get<TileRule2D>(e);
    r.symbol = schema::intern(symbol);
    r.sprite.id = sprite;
    r.solid = solid;
    JAGE_CHECK(ecs::set_parent(w, e, layer));
    return e;
}

JAGE_TEST(tiles, eight_neighbours_select_every_mask_and_resolve_across_unloaded_edges) {
    const auto layer_sprite = [](ecs::World& w, std::uint64_t sprite, float pos = 0.5f) {
        ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<renderer::SpriteRenderer>()}, {}, {}, {}, false});
        for (auto chunk : q.chunks()) for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (chunk.get_read<renderer::SpriteRenderer>()[i].sprite.id != sprite) continue;
            const auto* t = w.get_read<Transform>(chunk.entities()[i]);
            if (t && t->position.x == pos && t->position.y == pos) return true;
        }
        return false;
    };
    ecs::World w;
    const auto layer = w.create<TileLayer2D>();
    w.get<TileLayer2D>(layer)->radius = 0;
    for (unsigned m = 0; m < 256; ++m) {
        const auto e = rule(w, layer, "x", 1000 + m, false);
        w.get<TileRule2D>(e)->mask = static_cast<std::uint16_t>(m);
    }
    const auto center = page(w, layer, 0, 0, std::string(256, '.'));
    TileStats stats;
    std::string error;
    constexpr int dx[] = {0, 1, 1, 1, 0, -1, -1, -1};
    constexpr int dy[] = {1, 1, 0, -1, -1, -1, 0, 1};
    for (unsigned m = 0; m < 256; ++m) {
        std::string cells(256, '.');
        cells[136] = 'x';
        for (unsigned bit = 0; bit < 8; ++bit)
            if ((m & (1u << bit)) != 0) cells[static_cast<std::size_t>(136 + dx[bit] + dy[bit] * 16)] = 'x';
        w.get<TileChunk2D>(center)->cells = schema::intern(cells);
        if (!stream_tiles(w, stats, error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(layer_sprite(w, 1000 + m, 8.5f));
    }
    std::string edge(256, '.');
    edge[0] = 'x';
    w.get<TileChunk2D>(center)->cells = schema::intern(edge);
    edge[0] = '.'; edge[15] = 'x';
    const auto neighbour = page(w, layer, -1, 0, edge);
    JAGE_CHECK(stream_tiles(w, stats, error) && stats.resident == 1 && layer_sprite(w, 1064));
    w.set_enabled(neighbour, false);
    JAGE_CHECK(stream_tiles(w, stats, error) && stats.loaded == 1 && layer_sprite(w, 1000));
    w.get<TileChunk2D>(center)->cells = schema::intern("short");
    JAGE_CHECK(!stream_tiles(w, stats, error) && !error.empty() && layer_sprite(w, 1000));
    // a layer that does not read keeps its chunks and stops no other layer
    const auto second = w.create<TileLayer2D>();
    (void)rule(w, second, "y", 5000, false);
    w.get<TileRule2D>(ecs::Entity::from_id(ecs::children_of(w, second).front().id))->mask = 256;
    (void)page(w, second, 0, 0, "y" + std::string(255, '.'));
    JAGE_CHECK(!stream_tiles(w, stats, error) && !error.empty() && stats.loaded == 1 && layer_sprite(w, 5000) && layer_sprite(w, 1000));
    JAGE_CHECK(!stream_tiles(w, stats, error) && stats.loaded == 0 && stats.unloaded == 0);
    w.set_enabled(second, false);
    w.set_enabled(layer, false);
    JAGE_CHECK(stream_tiles(w, stats, error) && stats.unloaded == 2 && !layer_sprite(w, 1000) && !layer_sprite(w, 5000));
}

JAGE_TEST(tiles, tile_types_are_in_the_packages_of_both_sides_and_sprites_in_the_clients_alone) {
    for (const char* name : {"SpriteRenderer", "SpriteAnimator", "SpriteFrame2D"}) {
        const schema::Type* type = schema::find_type(name);
        JAGE_CHECK(type != nullptr && type->client && !streaming::is_server_component(*type) && streaming::is_client_component(*type));
    }
    for (const char* name : {"TileLayer2D", "TileChunk2D", "TileRule2D", "TileFocus2D", "TileResident2D"}) {
        const schema::Type* type = schema::find_type(name);
        JAGE_CHECK(type != nullptr && !type->client && streaming::is_server_component(*type) && streaming::is_client_component(*type));
    }
}

struct Side {
    std::vector<schema::Vec3> path;
    std::vector<float> contacts;  // step, kind, both sides, point, normal and speed of every record
    std::uint32_t sprites = 0, statics = 0;
};

// A character walks right over three blocks while a ball falls into the second; `dresser` is what tells a client from a server.
Side play_side(TileDresser dresser) {
    set_tile_dresser(dresser);
    Side out;
    ecs::World w;
    const auto hero = w.create<Transform, CharacterMotor, Body2D>();
    w.get<Transform>(hero)->position = {2, 2, 0};
    const auto ball = w.create<Transform, Collider, RigidBody, Body2D>();
    w.get<Transform>(ball)->position = {20.3f, 6, 0};
    *w.get<Collider>(ball) = collider_2d(Shape2D::Circle, {1, 1});
    const auto layer = w.create<TileLayer2D>();
    w.get<TileLayer2D>(layer)->focus.id = hero.id();
    (void)rule(w, layer, "x", 77, true);
    for (int x = -1; x <= 4; ++x) (void)page(w, layer, x, 0, std::string(16, 'x') + std::string(8, '.') + (x == 1 ? "xx" : "..") + std::string(230, '.'));
    set_contact_log(w, 256);
    sim::Simulation sim(w, 60);
    const auto side_of = [&](ecs::Entity e) {
        for (; e.valid(); e = ecs::parent_of(w, e)) {
            if (e == hero || e == ball) return e == hero ? 1000.0f : 2000.0f;
            if (const auto* r = w.get_read<TileResident2D>(e)) return static_cast<float>(r->x);
        }
        return -1000.0f;
    };
    std::uint64_t cursor = 0;
    for (int i = 0; i < 420; ++i) {
        JAGE_CHECK(sim.step_once() == 1);
        ContactRecord records[64];
        const std::uint32_t n = read_contacts(w, cursor, records);
        for (std::uint32_t k = 0; k < n; ++k) {
            const ContactRecord& r = records[k];
            for (const float v : {static_cast<float>(r.step), static_cast<float>(static_cast<int>(r.kind)), side_of(r.a), side_of(r.b), r.point.x, r.point.y, r.point.z, r.normal.x, r.normal.y,
                                  r.normal.z, r.speed})
                out.contacts.push_back(v);
        }
        MotorInput input;
        input.x = 1;
        input.jump = i % 90 == 60;
        JAGE_CHECK(motor_step(w, hero, input, 1.0f / 60));
        out.path.push_back(w.get_read<Transform>(hero)->position);
        out.path.push_back(w.get_read<Transform>(ball)->position);
    }
    ecs::Query sprites(w, ecs::QueryDesc{{ecs::type_id<renderer::SpriteRenderer>()}, {}, {}, {}, false});
    out.sprites = static_cast<std::uint32_t>(sprites.entity_count());
    out.statics = physics::stats(w).statics;
    physics::release(w);
    return out;
}

JAGE_TEST(tiles, a_server_and_a_client_get_the_same_contacts_from_the_same_layer) {
    jobs::start(4);
    const Side server = play_side(nullptr), client = play_side(&player::draw_tile_chunk);
    jobs::stop();
    std::printf("    hero to x %.4f, %zu contact values, client sprites %u\n", static_cast<double>(client.path[client.path.size() - 2].x), client.contacts.size(), client.sprites);
    JAGE_CHECK(server.sprites == 0 && client.sprites != 0 && server.statics == client.statics && server.statics == 3);
    JAGE_CHECK(client.contacts.size() >= 11 && client.path[client.path.size() - 2].x > 17);
    const auto equal = [](const auto& a, const auto& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0; };
    JAGE_CHECK(equal(server.contacts, client.contacts) && equal(server.path, client.path));
}

// Bug: the sprites' function was one per process, so a host's server world held up to 256 sprites a block that nobody drew.
JAGE_TEST(tiles, a_server_world_beside_a_client_world_creates_no_sprite) {
    set_tile_dresser(&player::draw_tile_chunk, &player::draws_tile_sprites);
    const auto session = [](replication::NetRole role, const char* name) {
        replication::SessionOptions options;
        options.role = role;
        options.name = name;
        return std::make_unique<replication::Session>(std::move(options));
    };
    const auto server = session(replication::NetRole::Server, "tiles-server"), client = session(replication::NetRole::Client, "tiles-client");
    ecs::World &sw = server->world(), &cw = client->world();
    for (ecs::World* w : {&sw, &cw}) {
        const auto layer = w->create<TileLayer2D>();
        w->get<TileLayer2D>(layer)->radius = 0;
        (void)rule(*w, layer, "x", 77, true);
        (void)page(*w, layer, 0, 0, std::string(256, 'x'));
    }
    const auto sprites = [](ecs::World& w) {
        ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<renderer::SpriteRenderer>()}, {}, {}, {}, false});
        return q.entity_count();
    };
    TileStreamer on_server(sw), on_client(cw);
    TileStats stats;
    std::string error;
    JAGE_CHECK(on_client.update(stats, error) && stats.loaded == 1 && stats.boxes == 1 && stats.sprites == 256 && sprites(cw) == 256);
    JAGE_CHECK(on_server.update(stats, error) && stats.loaded == 1 && stats.boxes == 1 && stats.sprites == 0 && sprites(sw) == 0);
    // whoever presents the server world sees its sprites, and they go when he looks elsewhere
    player::present_world(&sw);
    JAGE_CHECK(on_server.update(stats, error) && stats.loaded == 1 && stats.unloaded == 1 && stats.sprites == 256 && sprites(sw) == 256);
    JAGE_CHECK(on_client.update(stats, error) && stats.planned == 0 && sprites(cw) == 256);
    player::present_world(nullptr);
    JAGE_CHECK(on_server.update(stats, error) && stats.loaded == 1 && stats.sprites == 0 && sprites(sw) == 0);
    JAGE_CHECK(on_server.update(stats, error) && stats.planned == 0 && stats.resident == 1);
}

JAGE_TEST(tiles, a_scene_tile_clones_a_template_subtree_and_streams_it_out) {
    jobs::start(4);
    {
        ecs::World w;
        const auto prefab = w.create<Transform, scene::PrefabTemplate>();
        const auto part = w.create<Transform, scene::PrefabTemplate>();
        JAGE_CHECK(ecs::set_parent(w, part, prefab));
        w.set_enabled(prefab, false);
        w.set_enabled(part, false);
        const auto layer = w.create<TileLayer2D>();
        const auto r = rule(w, layer, "p", 0, false);
        w.get<TileRule2D>(r)->prefab.id = prefab.id();
        page(w, layer, 0, 0, "p" + std::string(255, '.'));
        sim::Simulation sim(w, 60);
        JAGE_CHECK(sim.step_once() == 1);
        ecs::Entity clone;
        ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<TileResident2D>()}, {}, {}, {}, false});
        for (auto chunk : q.chunks()) for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const auto children = ecs::children_of(w, chunk.entities()[i]);
            if (children.size() == 1) clone = ecs::Entity::from_id(children.front().id);
        }
        JAGE_CHECK(clone.valid() && clone != prefab && w.enabled(clone) && ecs::children_of(w, clone).size() == 1);
        if (clone.valid()) JAGE_CHECK(w.get_read<Transform>(clone)->position.x == 0.5f);
        w.get<TileLayer2D>(layer)->center = {64, 0};
        JAGE_CHECK(sim.step_once() == 1);
        JAGE_CHECK(!w.alive(clone) && w.alive(prefab) && w.alive(part));
        // a part without the marker would come out disabled: the layer names it instead
        w.remove(part, ecs::type_id<scene::PrefabTemplate>());
        w.get<TileLayer2D>(layer)->center = {0, 0};
        physics::TileStats stats;
        std::string error;
        JAGE_CHECK(!physics::stream_tiles(w, stats, error) && error.find("every entity") != std::string::npos);
    }
    jobs::stop();
}

JAGE_TEST(tiles, a_million_cells_keep_only_nine_chunks_and_one_draw) {
    auto dev = test::try_create_native_device("tilemap", true);
    if (!test::require_graphics_device(dev, "streaming tile layer")) return;
    jobs::start(4);
    struct Stop { ~Stop() { jobs::stop(); } } stop;
    renderer::Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) { JAGE_CHECK(false); return; }
    ecs::World w;
    renderer::SpriteScene sample;
    if (!renderer::build_sprite_scene(renderer, w, sample, error)) { JAGE_CHECK(false); return; }
    for (auto e : {sample.red, sample.blue, sample.loose, sample.multiply}) w.destroy(e);
    const auto layer = w.create<TileLayer2D>();
    w.get<TileLayer2D>(layer)->center = {504, 504};
    rule(w, layer, "x", renderer::SpriteScene::kRed, true);
    for (int y = 0; y < 1000; y += 16) for (int x = 0; x < 1000; x += 16) {
        std::string cells(256, '.');
        for (int j = 0; j < 16 && y + j < 1000; ++j) for (int i = 0; i < 16 && x + i < 1000; ++i)
            cells[static_cast<std::size_t>(j * 16 + i)] = 'x';
        page(w, layer, x / 16, y / 16, cells);
    }
    TileStats stats;
    const auto start = platform::monotonic_ns();
    if (!stream_tiles(w, stats, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    const auto loaded = platform::monotonic_ns();
    JAGE_CHECK(stats.sources == 3969 && stats.loaded == 9 && stats.sprites == 2304 && stats.boxes == 9);
    const auto hash = stats.hash;
    physics::sync(w);
    const auto bodies = physics::state_hash(w);
    JAGE_CHECK(hash == 0x984f407699f31a7dull && bodies == 0x77d894da0444a730ull);
    JAGE_CHECK(physics::stats(w).statics == 9);
    physics::Hit hit;
    JAGE_CHECK(physics::raycast_2d(w, {504, 529}, {0, -1}, 4, hit) && std::fabs(hit.distance - 1) < 0.001f);
    w.get<Transform>(sample.camera)->position = {504, 504, 5};
    w.get<renderer::Camera>(sample.camera)->ortho_size = 24;
    w.advance_tick();
    auto settings = renderer::sprite_scene_settings();
    settings.width = settings.height = 384;
    std::vector<std::uint8_t> pixels;
    const auto render_start = platform::monotonic_ns();
    const bool drawn = renderer.render_to_image(w, settings, pixels, error);
    const auto rendered = platform::monotonic_ns();
    JAGE_CHECK(drawn && renderer.sprite_draws() == 1 && renderer.stats().visible == 2304);
    if (drawn) JAGE_CHECK(pixels[(192 * 384 + 192) * 4] > 230);
    JAGE_CHECK(stream_tiles(w, stats, error) && !stats.loaded && !stats.unloaded && stats.hash == hash);
    const auto still = platform::monotonic_ns();
    std::int64_t times[21]{};
    for (auto& time : times) {
        const auto begin = platform::monotonic_ns();
        JAGE_CHECK(stream_tiles(w, stats, error) && !stats.loaded && !stats.unloaded);
        JAGE_CHECK(renderer.render_to_image(w, settings, pixels, error) && renderer.sprite_draws() == 1);
        time = static_cast<std::int64_t>((platform::monotonic_ns() - begin) / 1000);
    }
    std::sort(std::begin(times), std::end(times));
    std::printf("    warm stream and draw with readback, 21 frames: median %lld us, p95 %lld us\n",
                static_cast<long long>(times[10]), static_cast<long long>(times[19]));
    w.get<TileLayer2D>(layer)->center.x += 16;
    JAGE_CHECK(stream_tiles(w, stats, error) && stats.loaded == 3 && stats.unloaded == 3 && stats.boxes == 3);
    physics::sync(w);
    JAGE_CHECK(physics::stats(w).statics == 9 && !physics::raycast_2d(w, {481, 529}, {0, -1}, 4, hit));
    std::printf("    1000x1000: load %lld us, render %lld us, steady %lld us, visible %u, draws %u, map %016llx, bodies %016llx\n",
                static_cast<long long>((loaded - start) / 1000), static_cast<long long>((rendered - render_start) / 1000),
                static_cast<long long>((still - rendered) / 1000), renderer.stats().visible, renderer.sprite_draws(),
                static_cast<unsigned long long>(hash), static_cast<unsigned long long>(bodies));
    physics::release(w);
}

// Server (no dresser) and client (sprite dresser) build identical ground and contacts from a .tileset.json layer with turned slopes.
JAGE_TEST(tiles, server_and_client_get_same_ground_and_contacts_from_a_tileset) {
    TileSetData ts;
    ts.name = "slope_net";
    TileDef floor_td;
    floor_td.id = 1;
    floor_td.name = "floor";
    floor_td.sprite = 77;
    floor_td.solid = true;
    floor_td.shape.kind = TileShapeKind::Full;
    TileDef slope_td;
    slope_td.id = 2;
    slope_td.name = "slope";
    slope_td.sprite = 78;
    slope_td.solid = true;
    JAGE_CHECK(parse_tile_shape("slope_bl", slope_td.shape));
    ts.tiles = {floor_td, slope_td};
    constexpr std::uint64_t kSetId = 0x33445566778899aaull;
    bind_tileset(kSetId, std::make_shared<const TileSetData>(ts));

    auto run_side = [&](TileDresser dresser) {
        set_tile_dresser(dresser);
        Side out;
        ecs::World w;
        const auto hero = w.create<Transform, CharacterMotor, Body2D>();
        w.get<Transform>(hero)->position = {2, 2, 0};
        const auto layer = w.create<TileLayer2D>();
        w.get<TileLayer2D>(layer)->focus.id = hero.id();
        w.get<TileLayer2D>(layer)->tile_set.id = kSetId;
        for (int bx = 0; bx <= 1; ++bx) {
            const auto ch = w.create<TileChunk2D>();
            auto& tc = *w.get<TileChunk2D>(ch);
            tc.x = bx;
            tc.y = 0;
            tc.rows.push_back(schema::intern("1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1"));
            tc.rows.push_back(schema::intern(bx == 0 ? ". . . . . . 2:4 1 1 2 . . . . . ." : ". . . . . . . . . . . . . . . ."));
            for (int r = 2; r < 16; ++r) tc.rows.push_back(schema::intern(". . . . . . . . . . . . . . . ."));
            JAGE_CHECK(ecs::set_parent(w, ch, layer));
        }
        set_contact_log(w, 256);
        sim::Simulation sim(w, 60);
        std::uint64_t cursor = 0;
        for (int i = 0; i < 240; ++i) {
            JAGE_CHECK(sim.step_once() == 1);
            ContactRecord records[64];
            const std::uint32_t n = read_contacts(w, cursor, records);
            for (std::uint32_t k = 0; k < n; ++k) {
                const ContactRecord& r = records[k];
                for (const float v : {static_cast<float>(r.step), static_cast<float>(static_cast<int>(r.kind)), r.point.x, r.point.y, r.normal.x, r.normal.y, r.speed})
                    out.contacts.push_back(v);
            }
            MotorInput input;
            input.x = 1;
            JAGE_CHECK(motor_step(w, hero, input, 1.0f / 60));
            out.path.push_back(w.get_read<Transform>(hero)->position);
        }
        ecs::Query sprites(w, ecs::QueryDesc{{ecs::type_id<renderer::SpriteRenderer>()}, {}, {}, {}, false});
        out.sprites = static_cast<std::uint32_t>(sprites.entity_count());
        out.statics = physics::stats(w).statics;
        physics::release(w);
        return out;
    };
    jobs::start(4);
    const Side server = run_side(nullptr), client = run_side(&player::draw_tile_chunk);
    jobs::stop();
    set_tile_dresser(&player::draw_tile_chunk, &player::draws_tile_sprites);
    unbind_tileset(kSetId);
    JAGE_CHECK(server.sprites == 0 && client.sprites > 0 && server.statics == client.statics);
    JAGE_CHECK(client.path.back().x > 12.0f);
    const auto equal = [](const auto& a, const auto& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0; };
    JAGE_CHECK(equal(server.contacts, client.contacts) && equal(server.path, client.path));
}
}  // namespace
