// The C# surface of the movement modifiers (manual 32, "Movement modifiers"): tests/services/MovementCalls.cs puts one on, changes it and takes it off.
#include <algorithm>
#include <array>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "jage/animation/movement.hpp"
#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/host.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace sc = jage::scripting;

namespace {

namespace ecs = jage::ecs;
namespace js = jage::core::json;
namespace pl = jage::platform;
namespace sa = jage::scene;

constexpr float kDegrees = 57.29578f;

js::Value parsed(const char* text) {
    js::Value v;
    js::ParseError fault;
    JAGE_CHECK(js::parse(text, v, fault));
    return v;
}

// A person of 1.75 m with an entity for every bone, whose rest pose holds the arms out.
struct Person {
    enum Bone : std::size_t { Hips, Spine, Chest, Neck, Head, LUpper, LLower, LHand, RUpper, RLower, RHand, LThigh, LShin, LFoot, RThigh, RShin, RFoot, Count };
    ecs::Entity figure;
    std::array<ecs::Entity, Count> bones;

    explicit Person(ecs::World& world) {
        const char* const names[] = {"Hips", "Spine", "Chest", "Neck", "Head", "LeftUpperArm", "LeftLowerArm", "LeftHand", "RightUpperArm", "RightLowerArm", "RightHand",
                                     "LeftUpperLeg", "LeftLowerLeg", "LeftFoot", "RightUpperLeg", "RightLowerLeg", "RightFoot"};
        const int parents[] = {-1, Hips, Spine, Chest, Neck, Chest, LUpper, LLower, Chest, RUpper, RLower, Hips, LThigh, LShin, Hips, RThigh, RShin};
        const an::Vec3 at[] = {{0, 0.95f, 0}, {0, 0.12f, 0}, {0, 0.2f, 0}, {0, 0.2f, 0}, {0, 0.1f, 0}, {0.18f, 0.14f, 0}, {0.28f, 0, 0}, {0.26f, 0, 0}, {-0.18f, 0.14f, 0}, {-0.28f, 0, 0}, {-0.26f, 0, 0},
                               {0.1f, 0, 0}, {0, -0.44f, 0.01f}, {0, -0.43f, -0.01f}, {-0.1f, 0, 0}, {0, -0.44f, 0.01f}, {0, -0.43f, -0.01f}};
        an::Avatar avatar;
        avatar.name = "person";
        for (std::size_t b = 0; b < Count; ++b) {
            avatar.skeleton.names.emplace_back(names[b]);
            avatar.skeleton.parents.push_back(parents[b]);
            avatar.skeleton.rest.push_back({at[b], {}, {1, 1, 1}});
        }
        an::register_avatar(0xb1, avatar);
        an::ClipSource still;
        still.name = "stand";
        still.duration = 1;
        still.settings.loop = true;
        an::register_clip(0xb2, an::compress(still, {}, &avatar.skeleton));
        an::Graph graph;
        std::vector<std::string> issues;
        JAGE_CHECK(an::graph_from_json(parsed(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"stand","clip":"00000000000000b2"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand","motion":0}]}}]})"), graph, issues) && issues.empty());
        an::register_graph(0xb3, graph);
        figure = world.create<sa::Transform, sa::LocalToWorld, an::Animator>();
        world.get<an::Animator>(figure)->avatar.id = 0xb1;
        world.get<an::Animator>(figure)->graph.id = 0xb3;
        for (std::size_t b = 0; b < Count; ++b) {
            bones[b] = world.create<sa::Transform, sa::LocalToWorld, sa::EntityName>();
            world.get<sa::Transform>(bones[b])->position = at[b];
            world.get<sa::EntityName>(bones[b])->name = jage::schema::intern(names[b]);
            JAGE_CHECK(ecs::set_parent(world, bones[b], parents[b] >= 0 ? bones[static_cast<std::size_t>(parents[b])] : figure));
        }
    }
    // where the renderer draws a bone
    [[nodiscard]] an::Vec3 drawn(const ecs::World& world, Bone b) const {
        const an::Presented p = an::presented(world);
        if (p.worlds != nullptr) if (const auto it = p.worlds->find(bones[b].id()); it != p.worlds->end()) return {it->second.at(0, 3), it->second.at(1, 3), it->second.at(2, 3)};
        JAGE_CHECK(false);  // the bone is not drawn
        return {};
    }
    // the degrees forward at the top of the trunk, which bends bone by bone, and the degrees an arm stands off from hanging straight down
    [[nodiscard]] std::array<float, 3> angles(const ecs::World& world) const {
        const auto way = [&](Bone from, Bone to) { return an::sub(drawn(world, to), drawn(world, from)); };
        const auto off = [](an::Vec3 v) { return std::atan2(std::hypot(v.x, v.z), -v.y) * kDegrees; };
        const an::Vec3 trunk = way(Chest, Neck);
        return {std::atan2(trunk.z, trunk.y) * kDegrees, off(way(LUpper, LHand)), off(way(RUpper, RHand))};
    }
};

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%" PRIx64, v);
    return b;
}

}  // namespace

JAGE_TEST(movement, a_modifier_is_put_on_changed_and_taken_off_from_csharp) {
    if (!jage::test::require_csharp()) return;
    an::reset_system();
    an::link_animation_components();
    jage::scene::link_builtin_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    an::MoveModifier tired;
    std::vector<std::string> issues;
    jage::core::json::Value doc;
    jage::core::json::ParseError wrong;
    JAGE_CHECK(jage::core::json::parse(R"({"format": "jage-move-modifier", "name": "tired", "in": 0.1, "out": 0.1, "parts": [{"kind": "pace", "walk": [1, 0.5]}]})", doc, wrong));
    JAGE_CHECK(an::modifier_from_json(doc, tired, issues) && issues.empty());
    an::register_modifier(0xa1, tired);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    JageSim* s = sc::bind(sim);
    const auto figure = world.create<jage::scene::Transform, an::Animator>();
    const jage::test::TempDir dir("movement-calls");
    const std::string out = dir.child("out.txt");
    const auto call = [&](const char* what) {
        std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
        for (const std::string& a : {hex(reinterpret_cast<std::uintptr_t>(s)), out, std::string(what), hex(figure.id())}) {
            argument += '\0';
            argument += a;
        }
        std::int32_t result = -1;
        const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "MovementModifier", argument, result, error);
        std::string text;
        JAGE_CHECK(jage::platform::read_text(out, text) && called && result == 0);
        if (!called || result != 0) std::printf("    %s: %s %s\n", what, error.c_str(), text.c_str());
        return text;
    };
    const auto wait = [&] { for (int i = 0; i < 12; ++i) an::tick_modifiers(world, 1.0 / 60); };
    JAGE_CHECK(call("nothing") == "done=False\nhas=False\nstrength=0.000\n");
    JAGE_CHECK(call("strength") == "done=False\nhas=False\nstrength=0.000\n");
    JAGE_CHECK(call("put") == "done=True\nhas=True\nstrength=0.000\n");
    wait();
    JAGE_CHECK(call("ask") == "done=False\nhas=True\nstrength=0.500\n");
    const auto& on = *world.get_read<an::MoveModifiers>(figure);
    JAGE_CHECK(on.active.size() == 1 && on.active[0].direction == 90 && on.active[0].seed == 7 && on.pace.walk == 0.75f);
    JAGE_CHECK(call("strength").starts_with("done=True\n"));
    wait();
    JAGE_CHECK(call("ask") == "done=False\nhas=True\nstrength=1.000\n");
    JAGE_CHECK(call("take").starts_with("done=True\n"));
    wait();
    JAGE_CHECK(call("ask") == "done=False\nhas=False\nstrength=0.000\n" && an::pace_of(world, figure).walk == 1);
    // a reaction goes its way until the dodge its asset allows
    an::MoveModifier blast;
    JAGE_CHECK(jage::core::json::parse(R"({"format": "jage-move-modifier", "name": "blast", "in": 0, "out": 0, "hold": "parts", "parts": [{"kind": "stagger", "way": [0, 2], "seconds": 0.5, "dodge_from": 0.4}]})", doc, wrong));
    JAGE_CHECK(an::modifier_from_json(doc, blast, issues) && issues.empty());
    an::register_modifier(0xa3, blast);
    JAGE_CHECK(call("break_off").starts_with("done=True\n") && call("react").starts_with("done=True\n"));
    an::tick_modifiers(world, 1.0 / 60);
    const auto pushed = [&] { return an::pace_of(world, figure).push; };
    JAGE_CHECK(pushed().x > 1 && std::fabs(pushed().z) < 0.001f && on.active[0].seed == 9 && an::pace_of(world, figure).control == 0);
    JAGE_CHECK(call("break_off").starts_with("done=False\n"));
    wait();
    JAGE_CHECK(call("break_off").starts_with("done=True\n"));
    an::tick_modifiers(world, 1.0 / 60);
    JAGE_CHECK(on.active.empty() && an::pace_of(world, figure).control == 1 && pushed().x == 0);
    JAGE_CHECK(call("react_from").starts_with("done=True\n"));
    an::tick_modifiers(world, 1.0 / 60);
    JAGE_CHECK(pushed().z > 2 && std::fabs(pushed().x) < 0.001f);
    sc::unbind(s);
}

JAGE_TEST(movement, a_layer_is_turned_off_and_on_from_csharp_and_keeps_its_weight) {
    if (!jage::test::require_csharp()) return;
    an::reset_system();
    an::link_animation_components();
    jage::scene::link_builtin_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    an::Avatar avatar;
    avatar.skeleton.names = {"Hips"};
    avatar.skeleton.parents = {-1};
    avatar.skeleton.rest = {an::Bone{}};
    an::register_avatar(0x51, avatar);
    an::Graph graph;
    std::vector<std::string> issues;
    jage::core::json::Value doc;
    jage::core::json::ParseError wrong;
    JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-anim-graph","name":"g","layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[{"name":"Stand"}]}},
        {"name":"Arms","weight":0.5,"machine":{"name":"Arms","default":"Rest","states":[{"name":"Rest"}]}}]})", doc, wrong));
    JAGE_CHECK(an::graph_from_json(doc, graph, issues) && issues.empty());
    an::register_graph(0x54, graph);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    JageSim* s = sc::bind(sim);
    const auto figure = world.create<jage::scene::Transform, an::Animator>();
    world.get<an::Animator>(figure)->graph.id = 0x54;
    world.get<an::Animator>(figure)->avatar.id = 0x51;
    const jage::test::TempDir dir("layer-calls");
    const std::string out = dir.child("out.txt");
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    for (const std::string& a : {hex(reinterpret_cast<std::uintptr_t>(s)), out, hex(figure.id())}) {
        argument += '\0';
        argument += a;
    }
    std::int32_t result = -1;
    const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "LayersOnAndOff", argument, result, error);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(out, text) && called && result == 0);
    if (!called || result != 0) std::printf("    %s %s\n", error.c_str(), text.c_str());
    // the base layer always plays, and a layer that is not there is off
    JAGE_CHECK(text == "first=True True 0.50\noff=True False 0.50\nweaker=True False 0.25\non=True True 0.25\nbase=True True 0.25 False\n");
    sc::unbind(s);
}

// Bug: a modifier's file that is not in the project's manifest left the figure as it was, and nothing named the file or the way out.
JAGE_TEST(movement, a_file_of_the_project_put_on_from_csharp_changes_the_drawn_figure) {
    if (!jage::test::require_csharp()) return;
    an::reset_system();
    an::link_animation_components();
    sa::link_builtin_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const jage::test::TempDir project("movement-project", false);
    const std::string moves = pl::join(project.path(), "assets/moves");
    const char* const bent = R"({"format":"jage-move-modifier","name":"bent","in":0.1,"parts":[{"kind":"posture","forward":[0,20]},{"kind":"posture","hangs":"Right"}]})";
    JAGE_CHECK(pl::create_directories(moves) && pl::write_text(pl::join(moves, "bent.movemod.json"), bent));
    {
        jage::assets::Database db(project.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
    }
    JAGE_CHECK(pl::write_text(pl::join(moves, "late.movemod.json"), bent));
    sc::bindings::reset();
    sc::bindings::bind_project(project.path());
    an::bind_project(project.path());

    struct Heard { std::vector<std::string> lines; jage::core::DiagnosticSink before = nullptr; void* user = nullptr; } heard;
    heard.before = jage::core::diagnostic_sink(&heard.user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
        auto* h = static_cast<Heard*>(u);
        if (d.severity >= jage::core::Severity::Warning) h->lines.emplace_back(d.message);
        if (h->before != nullptr) h->before(d, h->user);
    }, &heard);
    {
        ecs::World world;
        jage::sim::Simulation sim(world, 60);
        JageSim* s = sc::bind(sim);
        const Person person(world);
        const std::string out = project.child("out.txt");
        const auto put = [&](const char* file) {
            std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
            for (const std::string& a : {hex(reinterpret_cast<std::uintptr_t>(s)), out, std::string("file"), hex(person.figure.id()), std::string(file)}) {
                argument += '\0';
                argument += a;
            }
            std::int32_t result = -1;
            std::string text;
            const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "MovementModifier", argument, result, error);
            JAGE_CHECK(called && result == 0 && pl::read_text(out, text));
            return text.starts_with("done=True\n");
        };
        const auto frames = [&](int n) { for (int i = 0; i < n; ++i) (void)sim.frame(1'000'000'000 / 60); };
        frames(4);
        const auto even = person.angles(world);
        JAGE_CHECK(std::fabs(even[0]) < 0.5f && std::fabs(even[1] - 90) < 0.5f && std::fabs(even[2] - 90) < 0.5f);
        JAGE_CHECK(!put("moves/late.movemod.json") && !put("moves/late.movemod.json"));
        frames(20);
        const auto still = person.angles(world);
        for (std::size_t i = 0; i < even.size(); ++i) JAGE_CHECK(std::fabs(still[i] - even[i]) < 0.01f);
        const auto told = [&](std::string_view of) { return std::ranges::count_if(heard.lines, [&](const std::string& line) { return line.find(of) != std::string::npos; }); };
        JAGE_CHECK(told("moves/late.movemod.json") == 1 && told("the file is there: `jage assets scan` registers it") == 1);
        JAGE_CHECK(put("moves/bent.movemod.json"));
        frames(240);
        const auto now = person.angles(world);
        std::printf("    the drawn trunk %.1f degrees forward, the left arm %.1f and the right one %.1f off hanging\n", static_cast<double>(now[0]), static_cast<double>(now[1]), static_cast<double>(now[2]));
        JAGE_CHECK(std::fabs(now[0] - 20) < 1.5f && now[1] > 80 && now[2] < 12);
        sc::unbind(s);
    }
    jage::core::set_diagnostic_sink(heard.before, heard.user);
    an::bind_project("");
    an::reset_system();
    sc::bindings::bind_project({});
    sc::bindings::reset();
}

// Bug: a start or an end could be read by a system of the simulation, which another machine or a step that runs again does not tell the same.
JAGE_TEST(movement, starts_and_ends_reach_csharp_once_and_no_system_of_the_simulation) {
    if (!jage::test::require_csharp()) return;
    an::reset_system();
    an::link_animation_components();
    jage::scene::link_builtin_components();
    std::string error;
    JAGE_CHECK(sc::clr_start(sc::default_gc_profile(), error));
    const auto read = [](const char* text) {
        jage::core::json::Value v;
        jage::core::json::ParseError fault;
        JAGE_CHECK(jage::core::json::parse(text, v, fault));
        return v;
    };
    an::Avatar avatar;
    avatar.skeleton.names = {"Hips"};
    avatar.skeleton.parents = {-1};
    avatar.skeleton.rest = {an::Bone{}};
    an::register_avatar(0x51, avatar);
    an::ClipSource still;
    still.name = "still";
    still.duration = 1;
    still.settings.loop = true;
    an::register_clip(0x52, an::compress(still, {}, &avatar.skeleton));
    an::Graph graph;
    an::MoveModifier tired;
    std::vector<std::string> issues;
    JAGE_CHECK(an::graph_from_json(read(R"({"format":"jage-anim-graph","name":"g","motions":[{"name":"still","clip":"0000000000000052"}],"layers":[{"name":"Base","machine":{"name":"Base","default":"Still","states":[{"name":"Still","motion":0}]}}]})"), graph, issues));
    JAGE_CHECK(an::modifier_from_json(read(R"({"format":"jage-move-modifier","name":"tired","in":0,"out":0,"parts":[{"kind":"signal","event":"breath","value":2},{"kind":"signal","event":"silence","at":"end","value":3}]})"), tired, issues) && issues.empty());
    an::register_graph(0x53, graph);
    an::register_modifier(0xa1, tired);
    jage::ecs::World world;
    jage::sim::Simulation sim(world, 60);
    JageSim* s = sc::bind(sim);
    const jage::test::TempDir dir("movement-signals");
    const std::string out = dir.child("out.txt");
    std::string argument = hex(reinterpret_cast<std::uintptr_t>(sc::handle(world)));
    for (const std::string& a : {hex(reinterpret_cast<std::uintptr_t>(s)), out}) {
        argument += '\0';
        argument += a;
    }
    std::int32_t result = -1;
    const bool called = sc::clr_call(sc::find_script_file("ServicesFixture.dll"), "ServicesFixture.Calls, ServicesFixture", "MovementSignals", argument, result, error);
    std::string text;
    JAGE_CHECK(jage::platform::read_text(out, text) && called && result == 0);
    std::printf("    %s%s\n", error.c_str(), text.c_str());
    JAGE_CHECK(text.find("before=0\n") != std::string::npos && text.find("event=breath:Start\n") != std::string::npos && text.find("outside=2 0\n") != std::string::npos);
    JAGE_CHECK(text.find("shown=breath:start:2:1:True silence:end:3:1:True\n") != std::string::npos);
    JAGE_CHECK(text.find("stepped=Movement.Signals in system services.signals_Simulation") != std::string::npos);
    sc::unbind(s);
}
