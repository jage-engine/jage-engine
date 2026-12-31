// C# navigation on the server's closure (manual 47, "C#"): this executable links jage::scripting and jage::navigation alone.
#include <bit>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <string>

#include "scenes.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"

namespace nav = jage::navigation;
namespace sc = jage::scripting;
using nav::Vec3;
using Results = std::map<std::string, std::string, std::less<>>;

namespace {

std::string hex(std::uint64_t v, int width = 0) {
    char b[24];
    std::snprintf(b, sizeof b, width == 16 ? "%016" PRIx64 : "%" PRIx64, v);
    return b;
}
std::string bits(float v) { char b[16]; std::snprintf(b, sizeof b, "%08x", std::bit_cast<std::uint32_t>(v)); return b; }
std::string vec(Vec3 v) { return bits(v.x) + " " + bits(v.y) + " " + bits(v.z); }
std::string path_text(const nav::PathResult& p, const Vec3* corners) {
    std::string t = std::to_string(static_cast<int>(p.status)) + " " + (p.partial ? "1" : "0") + " " + (p.truncated ? "1" : "0") + " " + std::to_string(p.corners) + " " + std::to_string(p.polygons);
    for (std::uint32_t i = 0; i < p.corners; ++i) t += " " + vec(corners[i]);
    return t;
}

// Runs ServicesFixture.Calls.<method> on the world and simulation; its key=value lines (empty when the runtime is not built in).
Results call(const char* method, jage::ecs::World& world, jage::sim::Simulation& sim) {
    Results r;
    if (!jage::test::require_csharp()) return r;
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir dir(std::string("navigation-script-") + method);
    const std::string out = dir.child("out");
    JageSim* s = sc::bind(sim);
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    argument += '\0';
    argument += hex(reinterpret_cast<std::uintptr_t>(s));
    argument += '\0';
    argument += out;
    std::int32_t result = -1;
    const std::string fixture = sc::find_script_file("ServicesFixture.dll");
    JAGE_CHECK(!fixture.empty());
    const bool called = sc::clr_call(fixture, "ServicesFixture.Calls, ServicesFixture", method, argument, result, error);
    sc::unbind(s);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(out, text));
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at), eq = text.find('=', at);
        if (eq < end) r[text.substr(at, eq - at)] = text.substr(eq + 1, end - eq - 1);
        at = end == std::string::npos ? text.size() : end + 1;
    }
    if (!called || result != 0) std::printf("%s: %s %s\n", method, error.c_str(), r.count("error") != 0 ? r["error"].c_str() : "");
    JAGE_CHECK(called && result == 0);
    return r;
}

std::string at(const Results& r, std::string_view key) {
    const auto it = r.find(key);
    return it != r.end() ? it->second : std::string("<missing>");
}

}  // namespace

// Acceptance: Nav.Sample, FindPath, Raycast, RandomPoint, RandomReachablePoint, RequestPath and TryTakePath answer the bits of their C++ twins.
JAGE_TEST(script, csharp_navigation_equals_the_cpp_bits) {
    nav::link_navigation_components();
    jage::ecs::World w;
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(nav::detail::bake_reference("wall", set, error) && nav::load_tile_set(w, set, error));
    jage::sim::Simulation s(w, 30);
    const Results r = call("Nav", w, s);
    if (r.empty()) return;
    JAGE_CHECK(at(r, "flow") == "True 4 5 3 0");
    JAGE_CHECK(at(r, "hex") == "2 4 1");
    JAGE_CHECK(at(r, "points") == "3 0 1");
    JAGE_CHECK(at(r, "invalid") == "False");
    const nav::NavQuery q{};

    nav::NavHit hit;
    const bool found = nav::sample(w, Vec3{20, 0.5f, 20}, q, hit);
    const std::string sample = std::string(found ? "True" : "False") + " " + vec(hit.point) + " " + hex(hit.polygon.value, 16);
    std::printf("    sample  C# %s\n            C++ %s\n", at(r, "sample").c_str(), sample.c_str());
    JAGE_CHECK(at(r, "sample") == sample);

    Vec3 corners[64], two[2];
    const nav::PathResult full = nav::find_path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, q, corners);
    JAGE_CHECK(at(r, "path") == path_text(full, corners));
    const nav::PathResult cut = nav::find_path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, q, two);
    JAGE_CHECK(cut.truncated && at(r, "short") == path_text(cut, two));

    nav::RayResult ray;
    const bool walked = nav::raycast(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, q, ray);
    const std::string ray_text = std::string(walked ? "True" : "False") + " " + (ray.hit ? "True" : "False") + " " + bits(ray.t) + " " + vec(ray.point) + " " + vec(ray.normal) + " " + hex(ray.polygon.value, 16);
    std::printf("    ray     C# %s\n            C++ %s\n", at(r, "ray").c_str(), ray_text.c_str());
    JAGE_CHECK(at(r, "ray") == ray_text);

    jage::core::Rng rng = jage::core::Rng::stream(7, std::uint64_t{0x1234});
    std::string points;
    for (int i = 0; i < 4; ++i) {
        nav::NavHit p;
        const bool drawn = nav::random_point(w, q, rng, p);
        points += std::string(drawn ? "1 " : "0 ") + vec(p.point) + " " + hex(p.polygon.value, 16) + " ";
    }
    points += std::to_string(rng.state().block) + " " + std::to_string(rng.state().position);
    JAGE_CHECK(at(r, "random") == points);
    std::string around;
    for (int i = 0; i < 4; ++i) {
        nav::NavHit p;
        const bool drawn = nav::random_reachable_point(w, Vec3{44, 0, 8}, 40, q, rng, p);
        around += std::string(drawn ? "1 " : "0 ") + vec(p.point) + " " + hex(p.polygon.value, 16) + " ";
    }
    around += std::to_string(rng.state().block) + " " + std::to_string(rng.state().position);
    JAGE_CHECK(at(r, "around") == around);
    const std::string reachable = path_text(nav::find_path(w, Vec3{8, 0, 8}, Vec3{88, 0, 8}, q, {}), nullptr) + " " + path_text(nav::find_path(w, Vec3{8, 0, 8}, Vec3{48, 3, 12}, q, {}), nullptr);
    std::printf("    reachable without a corner span: C# %s\n", at(r, "reachable").c_str());
    JAGE_CHECK(at(r, "reachable") == reachable);

    JAGE_CHECK(at(r, "nomesh") == std::to_string(static_cast<int>(nav::NavStatus::NoMesh)));
    std::printf("    request %s, while pending %s, a dead entity %s\n", at(r, "request").c_str(), at(r, "pending").c_str(), at(r, "dead").c_str());
    JAGE_CHECK(at(r, "request") == "True" && at(r, "pending") == "False Pending" && at(r, "dead") == "False");

    s.step_once();
    const Results t = call("NavTake", w, s);
    const jage::ecs::Entity agent = jage::ecs::Entity::from_id(std::stoull(at(r, "entity")));
    nav::PathResult taken, taken_short;
    JAGE_CHECK(nav::take_path(w, agent, corners, taken) && nav::take_path(w, agent, two, taken_short));
    std::printf("    taken   C# %s\n", at(t, "taken").c_str());
    JAGE_CHECK(at(t, "taken") == "True " + path_text(taken, corners));
    JAGE_CHECK(taken_short.truncated && at(t, "short") == "True " + path_text(taken_short, two));
    JAGE_CHECK(path_text(taken, corners) == path_text(full, corners));
}

// Acceptance: whether a spot itself can be reached is Nav.Sample, how far its answer lies from the spot, and Nav.FindPath without corners;
// the search alone snaps a spot on a steep ramp to the floor below and calls it reached.
JAGE_TEST(script, a_spot_is_reachable_only_where_the_mesh_holds_it) {
    nav::link_navigation_components();
    jage::ecs::World w;
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(nav::detail::bake_reference("steps", set, error) && nav::load_tile_set(w, set, error));
    jage::sim::Simulation s(w, 30);
    const Results r = call("NavReach", w, s);
    if (r.empty()) return;
    std::printf("    0.9 m step %s, 1.0 m step %s, on the 50 degree ramp %s (the search alone: %s), out of nodes %s\n", at(r, "step").c_str(), at(r, "high").c_str(), at(r, "ramp").c_str(), at(r, "snapped").c_str(), at(r, "nodes").c_str());
    JAGE_CHECK(at(r, "step") == "Yes" && at(r, "high") == "No" && at(r, "ramp") == "No" && at(r, "snapped") == "Complete False" && at(r, "nodes") == "Unknown");
}

// Acceptance: Nav.SetDestination, Warp and Stop act on the rows as their C++ twins do; the agent walks after the steps.
JAGE_TEST(script, csharp_agents_equal_the_cpp_calls) {
    nav::link_navigation_components();
    jage::ecs::World w;
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(nav::detail::bake_reference("wall", set, error) && nav::load_tile_set(w, set, error));
    jage::sim::Simulation s(w, 30);
    const Results r = call("NavAgentCalls", w, s);
    if (r.empty()) return;
    nav::NavHit hit;
    JAGE_CHECK(nav::sample(w, Vec3{10, 0.5f, 10}, nav::NavQuery{}, hit));
    std::printf("    destination %s, warp %s, bare %s\n", at(r, "destination").c_str(), at(r, "warp").c_str(), at(r, "bare").c_str());
    JAGE_CHECK(at(r, "destination") == "True" && at(r, "warp") == "True " + vec(hit.point) && at(r, "bare") == "False False");
    // Nav.Bake on a world without a static collider is refused and leaves the meshes
    JAGE_CHECK(at(r, "bake") == "False" && nav::has_mesh(w));
    const jage::ecs::Entity agent = jage::ecs::Entity::from_id(std::stoull(at(r, "agent")));
    const nav::NavAgent* a = w.get_read<nav::NavAgent>(agent);
    JAGE_CHECK(a != nullptr && a->has_destination && a->destination.x == 88 && w.has<nav::NavPath>(agent));
    for (int i = 0; i < 60; ++i) s.step_once();
    a = w.get_read<nav::NavAgent>(agent);
    std::printf("    after 60 steps: state %d at x %.2f\n", a != nullptr ? static_cast<int>(a->state) : -1, a != nullptr ? static_cast<double>(a->mesh_position.x) : 0.0);
    JAGE_CHECK(a != nullptr && a->state == nav::NavAgentState::Moving && a->mesh_position.x > 14);
    const Results t = call("NavStop", w, s);
    a = w.get_read<nav::NavAgent>(agent);
    JAGE_CHECK(at(t, "stop") == "True" && a != nullptr && !a->has_destination && a->state == nav::NavAgentState::Idle && a->corridor.empty());
}

// Acceptance: Nav.TryGetLink reads the link an agent is on as the C++ row holds it, Nav.CompleteLink ends its Script traversal and the
// agent lands at the link's end in the next step with NavLinkLeft.
JAGE_TEST(script, csharp_links_equal_the_cpp_calls) {
    nav::link_navigation_components();
    jage::ecs::World w;
    nav::TileSet set;
    std::string error;
    JAGE_CHECK(nav::detail::bake_reference("wall", set, error) && nav::load_tile_set(w, set, error));
    jage::sim::Simulation s(w, 30);
    const jage::ecs::Entity link = w.create();
    nav::NavLink l;
    l.start = Vec3{44, 0, 8};
    l.end = Vec3{52, 0, 8};
    l.cost = 1;
    l.bidirectional = false;
    l.traverse = nav::NavLinkTraverse::Script;
    JAGE_CHECK(w.set(link, l));
    const jage::ecs::Entity agent = w.create();
    JAGE_CHECK(w.set(agent, jage::scene::Transform::from_position(Vec3{8, 0, 8})) && nav::set_destination(w, agent, Vec3{88, 0, 8}));
    int steps = 0;
    for (; steps < 600 && w.get_read<nav::NavAgent>(agent)->state != nav::NavAgentState::OnLink; ++steps) s.step_once();
    const Results r = call("NavLinkCalls", w, s);
    if (r.empty()) return;
    const nav::NavAgent* a = w.get_read<nav::NavAgent>(agent);
    JAGE_CHECK(a->state == nav::NavAgentState::OnLink && !a->links.empty());
    const nav::NavPathLink on = a->links[0];
    const std::string expect = "True " + std::to_string(link.id()) + " 0 1 " + vec(on.start) + " " + vec(on.end) + " False";
    std::printf("    on the link after %d steps: C# %s\n                               C++ %s\n", steps, at(r, "link").c_str(), expect.c_str());
    JAGE_CHECK(at(r, "link") == expect);
    JAGE_CHECK(at(r, "complete") == "True" && at(r, "done") == "True" && at(r, "bare") == "False False");
    s.step_once();
    a = w.get_read<nav::NavAgent>(agent);
    const std::vector<nav::NavLinkLeft> left = nav::links_left(w);
    JAGE_CHECK(a->state != nav::NavAgentState::OnLink && a->polygon == on.to && left.size() == 1 && left[0].link.id == link.id());
}
