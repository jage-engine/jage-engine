// Links in the search and agents crossing them (manual 47, "Links").
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "mesh_impl.hpp"
#include "scenes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace d = jage::navigation::detail;
using nav::Vec3;
using jage::scene::Transform;

namespace {

bool load(jage::ecs::World& w, std::string_view scene) {
    nav::TileSet set;
    std::string error;
    const bool ok = d::bake_reference(scene, set, error) && nav::load_tile_set(w, set, error);
    if (!ok) std::printf("    %.*s: %s\n", static_cast<int>(scene.size()), scene.data(), error.c_str());
    return ok;
}

jage::ecs::Entity add_link(jage::ecs::World& w, Vec3 a, Vec3 b, float cost, bool both, nav::NavLinkKind kind, std::uint64_t stable) {
    const jage::ecs::Entity e = w.create();
    nav::NavLink l;
    l.start = a;
    l.end = b;
    l.cost = cost;
    l.bidirectional = both;
    l.kind = kind;
    JAGE_CHECK(w.set(e, l));
    JAGE_CHECK(w.set(e, jage::ecs::StableId{stable}));
    return e;
}

struct Answer {
    nav::PathResult r;
    Vec3 corners[64];
    nav::NavPathLink links[8];
};

Answer path(jage::ecs::World& w, Vec3 from, Vec3 to) {
    Answer a;
    a.r = nav::find_path(w, from, to, nav::NavQuery{}, a.corners, {}, a.links);
    return a;
}

float dist_xz(Vec3 a, Vec3 b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.z - b.z) * (a.z - b.z)); }

bool complete(const Answer& a) { return a.r.status == nav::NavStatus::Complete && !a.r.partial; }

}  // namespace

// Acceptance: a one-way jump, a ladder both ways and a teleport across tiles are taken where cheaper; a disabled link is not; a wide link is
// entered where the path comes; of two equal links the lower StableId; a link whose start tile a carve rebuilt still holds.
JAGE_TEST(links, jumps_ladders_and_teleports_are_taken_where_cheaper) {
    nav::link_navigation_components();
    {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "wall"));
        jage::sim::Simulation s(w, 30);
        const jage::ecs::Entity jump = add_link(w, Vec3{44, 0, 8}, Vec3{52, 0, 8}, 1, false, nav::NavLinkKind::Jump, 11);
        s.step_once();
        const Answer there = path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}), back = path(w, Vec3{88, 0, 8}, Vec3{8, 0, 8});
        std::printf("    wall: over the jump %u corners %u links, back %u corners %u links; %u link edges\n", there.r.corners, there.r.links, back.r.corners, back.r.links, nav::stats(w).links);
        JAGE_CHECK(complete(there) && there.r.links == 1 && there.links[0].link.id == jump.id() && there.links[0].kind == nav::NavLinkKind::Jump);
        const std::uint32_t c = there.links[0].corner;
        JAGE_CHECK(c + 1 < there.r.corners && dist_xz(there.corners[c], Vec3{44, 0, 8}) < 0.5f && dist_xz(there.corners[c + 1], Vec3{52, 0, 8}) < 0.5f);
        JAGE_CHECK(complete(back) && back.r.links == 0 && nav::stats(w).links == 1);
        // eight metres wide: entered at the point of its width nearest the way the path comes and left as far across
        w.get<nav::NavLink>(jump)->width = 8;
        s.step_once();
        const Answer wide = path(w, Vec3{40, 0, 11}, Vec3{56, 0, 11});
        const std::uint32_t wc = wide.links[0].corner;
        std::printf("    wide: entered at z %.3f, left at z %.3f\n", static_cast<double>(wide.corners[wc].z), static_cast<double>(wide.corners[wc + 1].z));
        JAGE_CHECK(complete(wide) && wide.r.links == 1 && std::fabs(wide.corners[wc].z - 11) < 0.1f && std::fabs(wide.corners[wc + 1].z - 11) < 0.1f);
        w.get<nav::NavLink>(jump)->width = 0;
        w.get<nav::NavLink>(jump)->enabled = false;
        s.step_once();
        JAGE_CHECK(nav::stats(w).links == 0 && path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}).r.links == 0);
        // a carve rebuilds the tile the jump starts on: its ends resolve again and it still holds
        w.get<nav::NavLink>(jump)->enabled = true;
        const jage::ecs::Entity box = w.create();
        nav::NavObstacle o;
        o.shape = nav::NavObstacleShape::Box;
        o.size = Vec3{2, 2, 2};
        JAGE_CHECK(w.set(box, Transform::from_position(Vec3{38, 1, 16})) && w.set(box, o) && w.set(box, jage::ecs::StableId{12}));
        s.step_once();
        const Answer carved = path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8});
        JAGE_CHECK(w.get_read<nav::NavObstacle>(box)->carved);
        JAGE_CHECK(complete(carved) && carved.r.links == 1 && dist_xz(carved.corners[carved.links[0].corner], Vec3{44, 0, 8}) < 0.5f);
    }
    {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "bridge"));
        jage::sim::Simulation s(w, 30);
        const jage::ecs::Entity ladder = add_link(w, Vec3{30, 0, 67}, Vec3{30, 4, 72}, -1, true, nav::NavLinkKind::Ladder, 5);
        s.step_once();
        const Answer up = path(w, Vec3{30, 0, 60}, Vec3{40, 4, 72}), down = path(w, Vec3{40, 4, 72}, Vec3{30, 0, 60});
        std::printf("    bridge: up the ladder %u links, down %u links\n", up.r.links, down.r.links);
        JAGE_CHECK(complete(up) && up.r.links == 1 && up.links[0].link.id == ladder.id() && up.links[0].kind == nav::NavLinkKind::Ladder && up.links[0].end.y > 3.5f);
        JAGE_CHECK(complete(down) && down.r.links == 1 && down.links[0].link.id == ladder.id() && down.links[0].start.y > 3.5f && down.links[0].end.y < 0.5f);
    }
    {
        jage::ecs::World w;
        JAGE_CHECK(load(w, "floor"));
        jage::sim::Simulation s(w, 30);
        const jage::ecs::Entity t7 = add_link(w, Vec3{4, 0, 4}, Vec3{60, 0, 60}, 1, false, nav::NavLinkKind::Teleport, 7);
        const jage::ecs::Entity t3 = add_link(w, Vec3{4, 0, 4}, Vec3{60, 0, 60}, 1, false, nav::NavLinkKind::Teleport, 3);
        s.step_once();
        const Answer jump = path(w, Vec3{2, 0, 2}, Vec3{62, 0, 62});
        const nav::StableId from{jump.links[0].from}, to{jump.links[0].to};
        std::printf("    floor: %u links, tile %d,%d to %d,%d, link %llu (StableId 3 is %llu)\n", jump.r.links, from.x(), from.z(), to.x(), to.z(), static_cast<unsigned long long>(jump.links[0].link.id),
                    static_cast<unsigned long long>(t3.id()));
        JAGE_CHECK(complete(jump) && jump.r.links == 1 && jump.links[0].kind == nav::NavLinkKind::Teleport && jump.links[0].link.id == t3.id() && from.x() != to.x() && from.z() != to.z());
        w.get<nav::NavLink>(t3)->enabled = false;
        w.get<nav::NavLink>(t7)->enabled = false;
        s.step_once();
        JAGE_CHECK(path(w, Vec3{2, 0, 2}, Vec3{62, 0, 62}).r.links == 0);
    }
}

// Acceptance: a link under a parent entity has its ends in its own space under the parent's, as the editor draws it.
JAGE_TEST(links, a_link_under_a_parent_resolves_its_ends_in_the_parents_space) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity parent = w.create();
    JAGE_CHECK(w.set(parent, Transform::from_position(Vec3{40, 0, 0})));
    const jage::ecs::Entity jump = add_link(w, Vec3{0, 0, 0}, Vec3{8, 0, 0}, 1, false, nav::NavLinkKind::Jump, 11);
    JAGE_CHECK(w.set(jump, Transform::from_position(Vec3{4, 0, 8})));
    JAGE_CHECK(jage::ecs::set_parent(w, jump, parent));
    s.step_once();
    const Answer there = path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8});
    const std::uint32_t c = there.r.links == 1 ? there.links[0].corner : 0;
    std::printf("    %u corners, %u links, entered at %.3f %.3f\n", there.r.corners, there.r.links, static_cast<double>(there.corners[c].x), static_cast<double>(there.corners[c].z));
    JAGE_CHECK(complete(there) && there.r.links == 1 && there.links[0].link.id == jump.id());
    JAGE_CHECK(c + 1 < there.r.corners && dist_xz(there.corners[c], Vec3{44, 0, 8}) < 0.5f && dist_xz(there.corners[c + 1], Vec3{52, 0, 8}) < 0.5f);
}

// Acceptance: the heuristic is lowered through the shortcuts by arithmetic over their ends: a chain of two teleports bounds the first one's
// exit by the gap to the second and the second's exit to the goal.
JAGE_TEST(links, shortcut_bounds_follow_chained_shortcuts) {
    d::Shortcut a, b;
    a.a[0] = 0;
    a.b[0] = 100;
    b.a[0] = 101;
    b.b[0] = 200;
    const d::Shortcut list[] = {a, b};
    const float goal[3] = {201, 0, 0};
    std::vector<float> bounds;
    std::vector<std::uint8_t> done;
    d::shortcut_bounds(list, goal, 1, bounds, done);
    std::printf("    bounds %.3f %.3f\n", static_cast<double>(bounds[0]), static_cast<double>(bounds[1]));
    JAGE_CHECK(bounds.size() == 2 && bounds[0] == 2 && bounds[1] == 1);
    d::shortcut_bounds(list, goal, 2, bounds, done);
    JAGE_CHECK(bounds[0] == 4 && bounds[1] == 2);
}

// Acceptance: an agent takes an Auto jump on its arc and a teleport at once, and waits on a Script link until the game completes it; each
// crossing records one NavLinkEntered and one NavLinkLeft.
JAGE_TEST(links, agents_cross_auto_and_script_links_with_their_events) {
    nav::link_navigation_components();
    const auto run = [](std::string_view scene, Vec3 from, Vec3 to, Vec3 a, Vec3 b, nav::NavLinkKind kind, nav::NavLinkTraverse traverse, float& peak, std::uint32_t& on_link_steps,
                        std::uint32_t& entered, std::uint32_t& left) {
        jage::ecs::World w;
        JAGE_CHECK(load(w, scene));
        jage::sim::Simulation s(w, 30);
        const jage::ecs::Entity link = add_link(w, a, b, 1, false, kind, 9);
        w.get<nav::NavLink>(link)->traverse = traverse;
        const jage::ecs::Entity e = w.create();
        JAGE_CHECK(w.set(e, Transform::from_position(from)) && nav::set_destination(w, e, to));
        JAGE_CHECK(!nav::complete_link(w, e));
        peak = -1e9f;
        on_link_steps = entered = left = 0;
        for (int i = 0; i < 1500; ++i) {
            s.step_once();
            const nav::NavAgent& ag = *w.get_read<nav::NavAgent>(e);
            for (const nav::NavLinkEntered& ev : nav::links_entered(w)) {
                ++entered;
                JAGE_CHECK(ev.entity.id == e.id() && ev.link.id == link.id() && ev.kind == kind && ev.traverse == traverse);
            }
            for (const nav::NavLinkLeft& ev : nav::links_left(w)) {
                ++left;
                JAGE_CHECK(ev.entity.id == e.id() && ev.link.id == link.id() && dist_xz(ev.end, b) < 0.5f);
            }
            if (ag.state == nav::NavAgentState::OnLink) {
                ++on_link_steps;
                peak = std::max(peak, w.get_read<Transform>(e)->position.y);
                // the game carries it for 30 steps, then completes the link
                if (traverse == nav::NavLinkTraverse::Script && on_link_steps == 30) JAGE_CHECK(nav::complete_link(w, e));
                if (traverse == nav::NavLinkTraverse::Auto) JAGE_CHECK(!nav::complete_link(w, e));
            }
            if (ag.state == nav::NavAgentState::Arrived) return dist_xz(w.get_read<Transform>(e)->position, to) < 0.05f;
        }
        return false;
    };
    float peak = 0;
    std::uint32_t steps = 0, entered = 0, left = 0;
    const bool jumped = run("wall", Vec3{8, 0, 8}, Vec3{88, 0, 8}, Vec3{44, 0, 8}, Vec3{52, 0, 8}, nav::NavLinkKind::Jump, nav::NavLinkTraverse::Auto, peak, steps, entered, left);
    std::printf("    jump: arrived %d, %u steps on the link, peak %.3f m, entered %u left %u\n", jumped, steps, static_cast<double>(peak), entered, left);
    JAGE_CHECK(jumped && entered == 1 && left == 1 && peak > 0.4f && steps >= 60 && steps <= 75);
    const bool teleported = run("floor", Vec3{2, 0, 2}, Vec3{62, 0, 62}, Vec3{4, 0, 4}, Vec3{60, 0, 60}, nav::NavLinkKind::Teleport, nav::NavLinkTraverse::Auto, peak, steps, entered, left);
    std::printf("    teleport: arrived %d, %u steps on the link, entered %u left %u\n", teleported, steps, entered, left);
    JAGE_CHECK(teleported && entered == 1 && left == 1 && steps == 0);
    const bool scripted = run("wall", Vec3{8, 0, 8}, Vec3{88, 0, 8}, Vec3{44, 0, 8}, Vec3{52, 0, 8}, nav::NavLinkKind::Custom, nav::NavLinkTraverse::Script, peak, steps, entered, left);
    std::printf("    script: arrived %d, %u steps on the link, entered %u left %u\n", scripted, steps, entered, left);
    JAGE_CHECK(scripted && entered == 1 && left == 1 && steps == 30 && peak < 0.5f);
}

// Failure class: a door is free but no shortcut to the heuristic, so a way through two of them back into a polygon the search had walked on
// from looked better than that polygon's own start: a ring of parents, and the way back through it never ended.
JAGE_TEST(links, free_links_back_into_the_start_polygon_end_the_search) {
    nav::link_navigation_components();
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(d::bake_reference("floor", set, error));
    const std::unique_ptr<nav::Mesh> m = nav::Mesh::create(nav::settings_of(set), 0, 16, error);
    JAGE_CHECK(m != nullptr);
    for (const nav::BakedTile& t : set.profiles[0].tiles) JAGE_CHECK(m->add_tile_copy(t.mesh_data, error));
    const auto door = [](Vec3 a, Vec3 b, std::uint64_t ordinal) {
        nav::LinkDesc l;
        l.start = a;
        l.end = b;
        l.cost = 0;
        l.bidirectional = false;
        l.ordinal = ordinal;
        return l;
    };
    const nav::LinkDesc links[] = {door(Vec3{10, 0, 10}, Vec3{40, 0, 10}, 1), door(Vec3{41, 0, 10}, Vec3{20, 0, 20}, 2), door(Vec3{5, 0, 5}, Vec3{25, 0, 25}, 3)};
    m->set_links(links);
    Vec3 corners[64];
    const nav::PathResult r = m->find_path(Vec3{2, 0, 2}, Vec3{62, 0, 62}, nav::NavQuery{}, corners);
    std::printf("    three free links about the start polygon: status %d, %u polygons, %u link edges\n", static_cast<int>(r.status), r.polygons, m->stats().links);
    JAGE_CHECK(r.status == nav::NavStatus::Complete && !r.partial && r.polygons <= 4 && m->stats().links == 2);
}

// Failure classes: a body held beside a link's start never entered it; an agent on a link landed on a polygon number of a tile that a carve
// had rebuilt under its end.
JAGE_TEST(links, a_body_beside_the_start_enters_and_lands_on_a_rebuilt_tile) {
    nav::link_navigation_components();
    jage::ecs::World w;
    JAGE_CHECK(load(w, "wall"));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity link = add_link(w, Vec3{44, 0, 8}, Vec3{52, 0, 8}, 1, false, nav::NavLinkKind::Custom, 9);
    w.get<nav::NavLink>(link)->traverse = nav::NavLinkTraverse::Script;
    const jage::ecs::Entity e = w.create();
    nav::NavAgent agent;
    agent.drive = nav::NavDrive::Velocity;
    JAGE_CHECK(w.set(e, Transform::from_position(Vec3{44, 0, 8.3f})) && w.set(e, agent) && nav::set_destination(w, e, Vec3{88, 0, 8}));
    for (int i = 0; i < 5; ++i) s.step_once();
    const bool on = w.get_read<nav::NavAgent>(e)->state == nav::NavAgentState::OnLink;
    const jage::ecs::Entity box = w.create();
    nav::NavObstacle o;
    o.shape = nav::NavObstacleShape::Box;
    o.size = Vec3{2, 2, 2};
    JAGE_CHECK(w.set(box, Transform::from_position(Vec3{56, 1, 16})) && w.set(box, o));
    s.step_once();
    JAGE_CHECK(nav::complete_link(w, e));
    s.step_once();
    s.step_once();
    const nav::NavAgent& a = *w.get_read<nav::NavAgent>(e);
    nav::NavHit here;
    const bool sampled = nav::sample(w, Vec3{52, 0, 8}, nav::NavQuery{}, here);
    std::printf("    0.3 m beside the start: on the link %d; landed on the rebuilt tile's polygon %d\n", on, sampled && here.polygon.value == a.polygon);
    JAGE_CHECK(on && sampled && here.polygon.value == a.polygon && dist_xz(a.mesh_position, Vec3{52, 0, 8}) < 0.1f);
}
