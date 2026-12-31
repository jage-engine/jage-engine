// The scene's origin (manual 18): the one lookup and the helpers that place a root, WorldPosition and Transform together.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace g = jage::core::geo;
namespace s = jage::scene;
using jage::core::Vec3d;

namespace {
double apart(const Vec3d& a, const Vec3d& b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); }
// 1 for the same turn
double same(const jage::core::Quatd& a, const jage::core::Quatd& b) { return std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w); }

struct Placed {
    e::World w;
    e::Entity origin{};
    explicit Placed(s::WorldSpace space) {
        if (space == s::WorldSpace::Local) return;
        origin = w.create<s::SceneOrigin>();
        s::SceneOrigin& o = *w.get<s::SceneOrigin>(origin);
        o.space = space;
        o.ecef = space == s::WorldSpace::Flat ? Vec3d{700000.25, 10, -400000.5} : g::to_ecef({54.5, 10.5, 0});
        o.frame_ecef = space == s::WorldSpace::Flat ? Vec3d{} : o.ecef;
    }
    e::Entity root(bool world_position) { return world_position ? w.create<s::Transform, s::WorldPosition>() : w.create<s::Transform>(); }
};
constexpr s::WorldSpace kSpaces[] = {s::WorldSpace::Local, s::WorldSpace::Flat, s::WorldSpace::Geodetic};
constexpr jage::schema::Quat kTurned{0, 0.38268343f, 0, 0.92387953f};
}  // namespace

JAGE_TEST(origin, a_root_is_placed_whole_in_every_space) {
    for (const s::WorldSpace space : kSpaces)
        for (const bool wp : {false, true}) {
            Placed p(space);
            const e::Entity r = p.root(wp);
            JAGE_CHECK(s::place_root_local(p.w, r, {12.5f, 3, -40}, kTurned));
            // both components name the same place, as the system that writes the Transforms sees it
            s::WorldPosition at;
            JAGE_CHECK(s::root_place(p.w, r, at) && apart(at.ecef, s::to_world(p.w, {12.5f, 3, -40})) < 1e-6);
            s::sync_world_transforms(p.w);
            const s::Transform t = *p.w.get_read<s::Transform>(r);
            JAGE_CHECK(std::fabs(t.position.x - 12.5f) < 1e-4f && std::fabs(t.position.y - 3) < 1e-4f && std::fabs(t.position.z + 40) < 1e-4f && std::fabs(t.rotation.y - kTurned.y) < 1e-5f);
            // a move in the world's coordinates keeps the facing
            Vec3d to = at.ecef, now{};
            to.z += 25.125;
            JAGE_CHECK(s::move_to(p.w, r, to) && s::place_of(p.w, r, now) && apart(now, to) < 1e-5);
            s::WorldPosition moved;
            JAGE_CHECK(s::root_place(p.w, r, moved) && same(moved.rotation, at.rotation) > 1 - 1e-6);
            s::sync_world_transforms(p.w);
            Vec3d drawn = s::to_world(p.w, p.w.get_read<s::Transform>(r)->position);
            JAGE_CHECK(apart(drawn, to) < 1e-4);
        }
}

JAGE_TEST(origin, a_geodetic_world_without_an_origin_takes_no_local_place) {
    e::World w;
    s::set_world_space(w, s::WorldSpace::Geodetic);
    const e::Entity r = w.create<s::Transform, s::WorldPosition>();
    const Vec3d stood = g::to_ecef({54.5, 10.5, 0});
    w.get<s::WorldPosition>(r)->ecef = stood;
    JAGE_CHECK(!s::place_root_local(w, r, {1, 2, 3}, {}) && apart(w.get_read<s::WorldPosition>(r)->ecef, stood) == 0 && w.get_read<s::Transform>(r)->position.x == 0);
    JAGE_CHECK(!s::follow_transform(w, r) && apart(w.get_read<s::WorldPosition>(r)->ecef, stood) == 0);
}

JAGE_TEST(origin, a_child_is_placed_by_its_transform_and_carried_by_its_root) {
    for (const s::WorldSpace space : kSpaces) {
        Placed p(space);
        const e::Entity ship = p.root(true), deck = p.w.create<s::Transform>(), chest = p.root(true);
        JAGE_CHECK(s::place_root_local(p.w, ship, {100, 0, 50}, kTurned));
        e::set_parent(p.w, deck, ship);
        e::set_parent(p.w, chest, deck);
        p.w.get<s::Transform>(deck)->position = {0, 2, 0};
        p.w.get<s::Transform>(deck)->scale = {2, 1, 1};
        p.w.get<s::Transform>(chest)->position = {1.5f, 0.5f, 0};
        Vec3d own{};
        JAGE_CHECK(s::place_of(p.w, chest, own) && own.x == 1.5 && s::move_to(p.w, chest, {1, 0.5, 0}) && p.w.get_read<s::Transform>(chest)->position.x == 1);
        s::WorldPosition carried;
        JAGE_CHECK(s::carried_place(p.w, chest, carried));
        // 2 m along the ship's x, which its heading of 45 degrees turns to (+x, -z), 2.5 m over its keel
        const Vec3d want = s::to_world(p.w, {100 + 1.41421356f, 2.5f, 50 - 1.41421356f});
        std::printf("    %s: the chest %.6f m from its place on the ship's deck\n", std::string(s::world_space_name(space)).c_str(), apart(carried.ecef, want));
        JAGE_CHECK(apart(carried.ecef, want) < 1e-3);
        s::WorldPosition ship_at;
        JAGE_CHECK(s::root_place(p.w, ship, ship_at) && same(carried.rotation, ship_at.rotation) > 1 - 1e-6);
    }
}

JAGE_TEST(origin, a_child_under_an_affine_root_is_carried_by_its_matrix) {
    for (const s::WorldSpace space : kSpaces) {
        Placed p(space);
        const e::Entity ship = p.root(true), chest = p.w.create<s::Transform>();
        JAGE_CHECK(s::place_root_local(p.w, ship, {100, 0, 50}, {}));
        p.w.add(ship, e::type_id<s::AffineTransform>());
        s::AffineTransform a;
        a.matrix[0] = -2;  // mirrored and stretched along x, sheared along y
        a.matrix[3] = 0.5;
        a.matrix[9] = 100;
        a.matrix[11] = 50;
        *p.w.get<s::AffineTransform>(ship) = a;
        e::set_parent(p.w, chest, ship);
        p.w.get<s::Transform>(chest)->position = {3, 4, 5};
        s::WorldPosition carried;
        JAGE_CHECK(s::carried_place(p.w, chest, carried) && apart(carried.ecef, s::to_world(p.w, {96, 4, 55})) < 1e-3);
    }
}

// The frame of a world's chunk grid: the world's own metres, or the level frame it was authored in, wherever the origin went since
JAGE_TEST(origin, a_place_reads_the_same_in_the_grid_frame_after_every_origin_move) {
    for (const s::WorldSpace space : kSpaces) {
        Placed p(space);
        const Vec3d authored = space == s::WorldSpace::Flat ? Vec3d{700040.5, 13, -399990.25} : Vec3d{40.25, 3, -10.5};
        s::GridFrame grid(p.w);
        const Vec3d place = grid.to_world(authored);
        const e::Entity r = p.root(space != s::WorldSpace::Local);
        JAGE_CHECK(s::move_to(p.w, r, place));
        JAGE_CHECK(grid.level() == (space == s::WorldSpace::Geodetic) && apart(grid.from_world(place), authored) < 1e-6);
        JAGE_CHECK(apart(grid.from_local(p.w.get_read<s::Transform>(r)->position), authored) < 1e-4);
        if (space == s::WorldSpace::Local) continue;
        s::SceneOrigin& o = *p.w.get<s::SceneOrigin>(p.origin);
        o.ecef = s::to_world(o, {5000, 0, 3000});
        grid.update(p.w);
        JAGE_CHECK(s::place_root(p.w, r, *p.w.get_read<s::WorldPosition>(r)));
        const Vec3d by_transform = grid.from_local(p.w.get_read<s::Transform>(r)->position);
        std::printf("    %s: %.6f m off by the Transform after a move of 5.8 km\n", std::string(s::world_space_name(space)).c_str(), apart(by_transform, authored));
        JAGE_CHECK(apart(grid.from_world(place), authored) < 1e-6 && apart(by_transform, authored) < 1e-2 && apart(grid.to_world(authored), place) < 1e-6);
    }
}

// What a system writes into the Transform starts at the place a game gave the WorldPosition before it
JAGE_TEST(origin, a_transform_is_led_to_its_world_position_before_a_system_moves_it) {
    for (const s::WorldSpace space : {s::WorldSpace::Flat, s::WorldSpace::Geodetic}) {
        Placed p(space);
        const e::Entity r = p.root(true);
        JAGE_CHECK(s::place_root_local(p.w, r, {1, 2, 3}, kTurned));
        const Vec3d to = s::to_world(p.w, {50, 2, 3});
        p.w.get<s::WorldPosition>(r)->ecef = to;
        s::lead_transform(p.w, r);
        s::Transform& t = *p.w.get<s::Transform>(r);
        JAGE_CHECK(std::fabs(t.position.x - 50) < 1e-4f && std::fabs(t.rotation.y - kTurned.y) < 1e-5f && apart(p.w.get_read<s::WorldPosition>(r)->ecef, to) == 0);
        t.position.x += 1;
        JAGE_CHECK(s::follow_transform(p.w, r) && apart(p.w.get_read<s::WorldPosition>(r)->ecef, s::to_world(p.w, {51, 2, 3})) < 1e-3);
    }
}

// The files of a local or a flat world without a WorldPosition come back from a load and a save byte for byte
JAGE_TEST(origin, a_document_without_a_world_position_is_saved_as_it_was) {
    namespace j = jage::core::json;
    namespace p = jage::platform;
    const std::string object = R"({"id":"aaaaab","stable":"5f1c2a7e90b3d461","name":"Quay","components":{"Transform":{"position":[120.5,3.0,-7.25],"rotation":[0.5,0.5,0.5,0.5],"scale":[1.0,2.0,1.0]}},"children":[]})";
    const std::string head = R"({"format":"jage-scene","version":)" + std::to_string(s::kSceneFormatVersion);
    const std::string tail = R"("singletons":{},"objects":["aaaaab"],"next_id":2})";
    struct Case { const char* file; std::string text; s::WorldSpace space; };
    const Case cases[] = {{"chunk.json", head + R"(,"name":"000_000","kind":"chunk","bounds":{"min":[0.0,-1.0,0.0],"max":[64.0,20.0,64.0]},)" + tail, s::WorldSpace::Local},
                          {"scene.json", head + R"(,"name":"harbour","kind":"scene",)" + tail, s::WorldSpace::Local},
                          {"scene.json", head + R"(,"name":"harbour","kind":"scene","space":"local",)" + tail, s::WorldSpace::Local},
                          {"scene.json", head + R"(,"name":"harbour","kind":"scene","space":"flat",)" + tail, s::WorldSpace::Flat}};
    const auto file_text = [](const std::string& text) {
        j::Value v;
        j::ParseError error;
        JAGE_CHECK(j::parse(text, v, error));
        return j::write(v) + "\n";
    };
    for (const Case& c : cases) {
        const jage::test::TempDir from("scene-saved-as-it-was", false), to("scene-saved-again", false);
        const std::string scene_text = file_text(c.text), object_text = file_text(object);
        JAGE_CHECK(p::create_directories(p::join(from.path(), "objects")) && p::write_text(p::join(from.path(), c.file), scene_text) &&
                   p::write_text(p::join(from.path(), "objects/aaaaab.json"), object_text));
        s::Document d;
        std::vector<s::Issue> issues;
        JAGE_CHECK(d.load(from.path(), issues) && d.space() == c.space && d.save(to.path(), issues) && issues.empty());
        std::string scene_back, object_back;
        JAGE_CHECK(p::read_text(p::join(to.path(), c.file), scene_back) && scene_back == scene_text);
        JAGE_CHECK(p::read_text(p::join(to.path(), "objects/aaaaab.json"), object_back) && object_back == object_text);
    }
}

// Bug: any WorldOrigin made a document without a space line geodetic, and a save wrote that beside one that says Flat
JAGE_TEST(origin, a_document_takes_the_space_its_world_origin_says_and_warns_of_a_contradiction) {
    namespace j = jage::core::json;
    namespace p = jage::platform;
    // `line`, `says`: the space in scene.json and in the WorldOrigin, "" for none; `saved`: the line after a save
    struct Case { const char* line; const char* says; s::WorldSpace space; const char* saved; bool warns; };
    const Case cases[] = {{"", "Flat", s::WorldSpace::Flat, "flat", false},         {"", "Geodetic", s::WorldSpace::Geodetic, "geodetic", false},
                          {"", "", s::WorldSpace::Geodetic, "geodetic", false},     {"flat", "", s::WorldSpace::Flat, "flat", false},
                          {"local", "Flat", s::WorldSpace::Local, "local", false},  {"geodetic", "Flat", s::WorldSpace::Flat, "geodetic", true},
                          {"flat", "Geodetic", s::WorldSpace::Geodetic, "flat", true}};
    const auto file_text = [](const std::string& text) {
        j::Value v;
        j::ParseError error;
        JAGE_CHECK(j::parse(text, v, error));
        return j::write(v) + "\n";
    };
    const auto scene_text = [&](const char* line) {
        const std::string space = *line != 0 ? R"("space":")" + std::string(line) + R"(",)" : std::string();
        return file_text(R"({"format":"jage-scene","version":)" + std::to_string(s::kSceneFormatVersion) + R"(,"name":"harbour","kind":"scene",)" + space + R"("singletons":{},"objects":["aaaaab"],"next_id":2})");
    };
    for (const Case& c : cases) {
        const jage::test::TempDir from("origin-space", false), to("origin-space-saved", false), third("origin-space-copy", false);
        const std::string says = *c.says != 0 ? R"(,"space":")" + std::string(c.says) + R"(")" : std::string();
        const std::string object = file_text(R"({"id":"aaaaab","stable":"5f1c2a7e90b3d461","name":"Quay","components":{"WorldOrigin":{"$v":2,"ecef":[4027893.0,307045.0,4919475.0],"frame_ecef":[4027893.0,307045.0,4919475.0])" + says + R"(}},"children":[]})");
        JAGE_CHECK(p::create_directories(p::join(from.path(), "objects")) && p::write_text(p::join(from.path(), "scene.json"), scene_text(c.line)) && p::write_text(p::join(from.path(), "objects/aaaaab.json"), object));
        std::vector<std::string> said;
        jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
            if (d.severity == jage::core::Severity::Warning && d.message.find("WorldOrigin") != std::string_view::npos) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
        }, &said, nullptr);
        s::Document d;
        std::vector<s::Issue> issues;
        const bool loaded = d.load(from.path(), issues);
        jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
        std::printf("    scene.json says \"%s\", its WorldOrigin \"%s\": %s%s%s\n", c.line, c.says, std::string(s::world_space_name(d.space())).c_str(), said.empty() ? "" : "; ", said.empty() ? "" : said[0].c_str());
        JAGE_CHECK(loaded && d.space() == c.space && d.names_space() == (*c.line != 0));
        JAGE_CHECK(said.size() == (c.warns ? 1u : 0u));
        if (c.warns) JAGE_CHECK(said[0].find("\"flat\"") != std::string::npos && said[0].find("\"geodetic\"") != std::string::npos && said[0].find("the WorldOrigin counts") != std::string::npos);
        // the file keeps its word: nothing is repaired behind the author's back
        const s::Document twin = d.copy();
        std::string saved, copied;
        JAGE_CHECK(d.save(to.path(), issues) && twin.save(third.path(), issues) && twin.space() == c.space);
        JAGE_CHECK(p::read_text(p::join(to.path(), "scene.json"), saved) && saved == scene_text(c.saved));
        JAGE_CHECK(p::read_text(p::join(third.path(), "scene.json"), copied) && copied == saved);
    }
}

JAGE_TEST(origin, a_geodetic_document_names_a_world_position_at_the_centre_of_the_earth) {
    s::Document d;
    d.set_space(s::WorldSpace::Geodetic);
    namespace j = jage::core::json;
    d.create("Buoy", {}).components["WorldPosition"] = j::Value(j::Object{});
    d.create("Quay", {}).components["WorldPosition"] = j::Value(j::Object{{"ecef", j::Value(j::Array{j::Value(3'900'000.0), j::Value(600'000.0), j::Value(5'000'000.0)})}});
    std::vector<s::Issue> issues;
    d.validate(issues);
    JAGE_CHECK(issues.size() == 1 && issues[0].entity == "Buoy" && issues[0].component == "WorldPosition");
    d.set_space(s::WorldSpace::Flat);
    issues.clear();
    d.validate(issues);
    JAGE_CHECK(issues.empty());
}

JAGE_TEST(origin, a_transform_written_alone_takes_the_world_position_with_it) {
    for (const s::WorldSpace space : {s::WorldSpace::Flat, s::WorldSpace::Geodetic}) {
        Placed p(space);
        const e::Entity r = p.root(true);
        JAGE_CHECK(s::place_root_local(p.w, r, {12.5f, 3, -40}, {}));
        p.w.get<s::WorldPosition>(r)->ecef.x += 1e-9;  // finer than the Transform names
        const s::WorldPosition fine = *p.w.get_read<s::WorldPosition>(r);
        s::sync_world_transforms(p.w);
        JAGE_CHECK(s::follow_transform(p.w, r) && std::memcmp(&fine.ecef, &p.w.get_read<s::WorldPosition>(r)->ecef, sizeof fine.ecef) == 0);
        p.w.get<s::Transform>(r)->position = {20, 5, -41};
        JAGE_CHECK(s::follow_transform(p.w, r) && apart(p.w.get_read<s::WorldPosition>(r)->ecef, s::to_world(p.w, {20, 5, -41})) == 0);
        s::sync_world_transforms(p.w);
        JAGE_CHECK(std::fabs(p.w.get_read<s::Transform>(r)->position.x - 20) < 1e-4f);
    }
}

// What is authored in the world's frame stands there under an origin that moved away from it: a root by its Transform, a sheared one by its matrix
JAGE_TEST(origin, authored_roots_stand_where_the_moved_origin_has_their_place) {
    for (const s::WorldSpace space : {s::WorldSpace::Flat, s::WorldSpace::Geodetic}) {
        Placed p(space);
        s::SceneOrigin& o = *p.w.get<s::SceneOrigin>(p.origin);
        s::SceneOrigin authored = o;
        authored.ecef = o.frame_ecef;
        o.ecef = space == s::WorldSpace::Flat ? Vec3d{1200.5, 0, -800.25} : g::to_ecef({54.51, 10.51, 0});
        const e::Entity plain = p.w.create<s::Transform>(), sheared = p.w.create<s::Transform, s::AffineTransform>(), child = p.w.create<s::Transform>();
        for (const e::Entity r : {plain, sheared, child}) p.w.get<s::Transform>(r)->position = {1000, 2, -700};
        e::set_parent(p.w, child, plain);
        s::AffineTransform& a = *p.w.get<s::AffineTransform>(sheared);
        a.matrix[9] = 1000; a.matrix[10] = 2; a.matrix[11] = -700;
        for (const e::Entity r : {plain, sheared, child}) s::place_authored(p.w, r);
        const Vec3d place = s::to_world(authored, {1000, 2, -700});
        const auto world = [&](const s::Transform& t) { return s::to_world(p.w, t.position); };
        const s::AffineTransform& m = *p.w.get_read<s::AffineTransform>(sheared);
        const Vec3d by_matrix = s::to_world(p.w, {static_cast<float>(m.matrix[9]), static_cast<float>(m.matrix[10]), static_cast<float>(m.matrix[11])});
        std::printf("    %s: the root %.6f m from its authored place, the sheared one %.6f m\n", std::string(s::world_space_name(space)).c_str(), apart(world(*p.w.get_read<s::Transform>(plain)), place), apart(by_matrix, place));
        JAGE_CHECK(apart(world(*p.w.get_read<s::Transform>(plain)), place) < 1e-3 && apart(by_matrix, place) < 1e-3 && p.w.get_read<s::Transform>(child)->position.x == 1000);
        // at the authored frame itself nothing is written
        o.ecef = o.frame_ecef;
        p.w.get<s::Transform>(plain)->position = {1000, 2, -700};
        s::place_authored(p.w, plain);
        JAGE_CHECK(p.w.get_read<s::Transform>(plain)->position.x == 1000 && p.w.get_read<s::Transform>(plain)->position.z == -700);
    }
}

JAGE_TEST(origin, the_lookup_is_kept_until_the_world_has_another_archetype) {
    e::World w, other;
    (void)w.create<s::Transform>();
    JAGE_CHECK(s::find_scene_origin(w) == nullptr && s::world_space(w) == s::WorldSpace::Local);
    const std::uint64_t before = s::origin_searches();
    for (int i = 0; i < 1000; ++i) JAGE_CHECK(s::find_scene_origin(w) == nullptr && s::world_space(w) == s::WorldSpace::Local);
    JAGE_CHECK(s::origin_searches() == before);
    // an origin made, moved to another archetype, dropped and made again is seen at once
    const e::Entity o = w.create<s::SceneOrigin>();
    w.get<s::SceneOrigin>(o)->space = s::WorldSpace::Flat;
    JAGE_CHECK(s::find_scene_origin(w) == w.get_read<s::SceneOrigin>(o) && s::world_space(w) == s::WorldSpace::Flat && s::find_scene_origin(other) == nullptr);
    w.add(o, e::type_id<s::Transform>());
    JAGE_CHECK(s::find_scene_origin(w) == w.get_read<s::SceneOrigin>(o));
    const std::uint64_t found = s::origin_searches();
    for (int i = 0; i < 1000; ++i) JAGE_CHECK(s::find_scene_origin(w) != nullptr);
    JAGE_CHECK(s::origin_searches() == found);
    w.destroy(o);
    JAGE_CHECK(s::find_scene_origin(w) == nullptr);
    const e::Entity again = w.create<s::SceneOrigin>();
    JAGE_CHECK(s::find_scene_origin(w) == w.get_read<s::SceneOrigin>(again));
}

// Of two origins every thread takes the same one, whichever stood when it looked first; one that is gone costs no search
JAGE_TEST(origin, two_origins_read_the_same_whenever_a_thread_looked_first) {
    e::World w;
    const e::Entity first = w.create<s::SceneOrigin, s::Transform>(), second = w.create<s::SceneOrigin>();
    w.get<s::SceneOrigin>(second)->space = s::WorldSpace::Flat;
    w.destroy(first);
    JAGE_CHECK(s::find_scene_origin(w) == w.get_read<s::SceneOrigin>(second));
    const e::Entity back = w.create<s::SceneOrigin, s::Transform>();
    const s::SceneOrigin* here = s::find_scene_origin(w);
    const s::SceneOrigin* there = nullptr;
    jage::test::Thread other([&] { there = s::find_scene_origin(w); });
    other.join();
    JAGE_CHECK(here == w.get_read<s::SceneOrigin>(back) && there == here);
    w.destroy(back);
    w.destroy(second);
    JAGE_CHECK(s::find_scene_origin(w) == nullptr);
    const std::uint64_t before = s::origin_searches();
    for (int i = 0; i < 100; ++i) JAGE_CHECK(s::find_scene_origin(w) == nullptr);
    JAGE_CHECK(s::origin_searches() == before);
}
