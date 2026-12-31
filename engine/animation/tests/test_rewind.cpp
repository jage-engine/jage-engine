// The last seconds of a figure: recorded without a trace in the simulation, drawn again as they were, and read from a file (manual chapter 32, "Rewind").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

#include "matching_rig.hpp"
#include "jage/animation/override.hpp"
#include "jage/animation/rewind.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/replication/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/test.hpp"

namespace an = jage::animation;
namespace rw = jage::animation::rewind;
namespace ecs = jage::ecs;
namespace sc = jage::scene;

namespace {

constexpr std::uint64_t kSkin = 0x7d41;
constexpr float kTick = 1.0f / 60, kSpeed = 4;
constexpr int kStands = 60, kRuns = 150, kCircles = 450, kStops = 540;

// Gives a figure the neutral rig's bones as entities below it.
std::vector<ecs::Entity> bones_below(ecs::World& world, ecs::Entity figure) {
    const an::Skeleton rig = matching_rig::biped();
    std::vector<ecs::Entity> bones;
    for (std::size_t b = 0; b < rig.names.size(); ++b) {
        const ecs::Entity bone = world.create<sc::Transform>();
        world.get<sc::Transform>(bone)->position = rig.rest[b].t;
        (void)ecs::set_parent(world, bone, rig.parents[b] < 0 ? figure : bones[static_cast<std::size_t>(rig.parents[b])]);
        bones.push_back(bone);
    }
    return bones;
}

// The neutral figure on a scripted way: it stands, starts, runs a circle and stops. Its bones are entities or a skin's palette.
struct Course {
    ecs::World world;
    ecs::Entity figure;
    std::vector<ecs::Entity> bones;
    float x = 0, z = 0, facing = 0;
    int tick = 0;

    explicit Course(bool bone_entities) {
        figure = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
        auto& matcher = *world.get<an::MotionMatcher>(figure);
        matcher.database.id = matching_rig::kDatabase;
        matcher.tag_mask = matching_rig::kGround;
        std::vector<ecs::Entity> named{figure};
        std::vector<std::string> names{"Figure"};
        if (bone_entities) {
            bones = bones_below(world, figure);
            named.insert(named.end(), bones.begin(), bones.end());
            const an::Skeleton rig = matching_rig::biped();
            names.insert(names.end(), rig.names.begin(), rig.names.end());
        }
        an::name_entities(world, named, names);
    }
    [[nodiscard]] float speed(int at) const {
        const float s = static_cast<float>(at) * kTick, from = static_cast<float>(kStands) * kTick, to = static_cast<float>(kCircles) * kTick;
        return at < kStands ? 0.0f : at < kCircles ? std::min(kSpeed, 16 * (s - from)) : std::max(0.0f, kSpeed - 16 * (s - to));
    }
    [[nodiscard]] float turning(int at) const { return at >= kRuns && at < kCircles ? 72.0f : 0.0f; }
    void step() {
        ++tick;
        auto& matcher = *world.get<an::MotionMatcher>(figure);
        matcher.trajectory.clear();
        float px = 0, pz = 0, yaw = 0, t = 0;
        for (const float horizon : matching_rig::kHorizons) {
            for (; t < horizon - 0.5f * kTick; t += kTick) go(tick + static_cast<int>(std::lround(t / kTick)), px, pz, yaw);
            matcher.trajectory.push_back({horizon, {px, pz}, yaw});
        }
        go(tick, x, z, facing);
        auto& at = *world.get<sc::Transform>(figure);
        at.position = {x, 0, z};
        at.rotation = an::qaxis_angle({0, 1, 0}, facing * 0.01745329252f);
        an::tick_world(world, static_cast<double>(kTick));
    }

private:
    void go(int at, float& px, float& pz, float& yaw) const {
        double sine = 0, cosine = 0;
        jage::core::detmath::sincos(static_cast<double>(yaw) * 0.017453292519943295, sine, cosine);
        px += static_cast<float>(sine) * speed(at) * kTick;
        pz += static_cast<float>(cosine) * speed(at) * kTick;
        yaw += turning(at) * kTick;
    }
};

using Shown = std::vector<an::Mat4>;
// What the renderer gets of the figure: its bones' world matrices, or its skin's palette under its root.
Shown shown(const Course& c) {
    Shown out;
    const auto& worlds = *an::presented(c.world).worlds;
    const auto at = [&](ecs::Entity e) { const auto it = worlds.find(e.id()); return it != worlds.end() ? it->second : sc::world_of(c.world, e); };
    out.push_back(at(c.figure));
    for (const ecs::Entity b : c.bones) out.push_back(at(b));
    if (c.bones.empty()) {
        Shown palette(matching_rig::biped().size());
        (void)an::model_bones(c.world, c.figure, kSkin, palette);
        for (const an::Mat4& m : palette) out.push_back(out[0] * m);
    }
    return out;
}
bool same(const Shown& a, const Shown& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Mat4)) == 0; }

struct Kept { std::uint64_t step; float alpha; Shown drawn; };
// Two frames a tick, as a display twice as fast as the simulation asks for them.
std::vector<Kept> drive(Course& c, int ticks) {
    std::vector<Kept> out;
    for (int i = 0; i < ticks; ++i) {
        c.step();
        for (const float alpha : {0.25f, 0.75f}) {
            an::present_world(c.world, alpha, kTick / 2);
            out.push_back({static_cast<std::uint64_t>(c.tick), alpha, shown(c)});
        }
    }
    return out;
}

void figure_assets() {
    matching_rig::register_assets();
    an::register_skin(kSkin, matching_rig::biped().names);
}

rw::Recording recorded(Course& c, bool ranked) {
    rw::Recording r;
    JAGE_CHECK(rw::snapshot(c.world.id(), c.figure, r));
    if (ranked) rw::rank_all(r);
    return r;
}

}  // namespace

JAGE_TEST(rewind, every_cut_of_a_start_a_circle_and_a_stop_names_its_take_its_cost_and_what_it_beat) {
    figure_assets();
    Course c(false);
    rw::start(c.world.id());
    struct Change { std::uint64_t step; std::int32_t take; float cost; std::uint32_t serial; };
    std::vector<Change> changes;
    std::uint32_t serial = 0;
    for (int i = 0; i < kStops; ++i) {
        c.step();
        const an::MotionMatchState& m = *c.world.get_read<an::MotionMatchState>(c.figure);
        if (m.jump_serial != serial) changes.push_back({static_cast<std::uint64_t>(c.tick), m.clip_index, m.last_cost, m.jump_serial});
        serial = m.jump_serial;
    }
    const rw::Recording r = recorded(c, true);
    const std::vector<rw::Cut> cuts = rw::cuts(r);
    const an::PoseDatabase db = matching_rig::database();
    JAGE_CHECK(r.figure == "Figure" && r.ticks.size() == static_cast<std::size_t>(kStops) && r.takes.size() == static_cast<std::size_t>(matching_rig::Takes));
    JAGE_CHECK(changes.size() >= 4 && cuts.size() == changes.size());
    std::vector<std::string> order;
    for (std::size_t i = 0; i < std::min(cuts.size(), changes.size()); ++i) {
        const rw::Tick& t = r.ticks[cuts[i].tick];
        const std::string name = db.clips[static_cast<std::size_t>(changes[i].take)].name;
        std::printf("    %s | %s\n", cuts[i].what.c_str(), cuts[i].why.c_str());
        JAGE_CHECK(t.step == changes[i].step && t.take == changes[i].take && t.cost == changes[i].cost);
        JAGE_CHECK(cuts[i].what.starts_with(name) && cuts[i].what.find("from tick " + std::to_string(t.step) + " on") != std::string::npos && !cuts[i].why.empty());
        const std::span<const rw::Ranked> rows = r.rows_of(t);
        JAGE_CHECK(rows.size() >= 3 && rows[0].take == t.take && rows[0].cost == t.cost && rows[0].refused == an::RowRefusal::None);
        // it cost the least, or a take had come to its end and a loop goes on
        for (std::size_t k = 1; k < rows.size(); ++k) JAGE_CHECK(rows[k].refused != an::RowRefusal::None || rows[k].cost >= t.cost || t.run_out);
        // the same take under a tag nobody asked for stands among the ones left out
        JAGE_CHECK(std::ranges::any_of(rows, [&](const rw::Ranked& row) { return row.take == matching_rig::Jump && row.refused == an::RowRefusal::Tags && rw::refusal_text(r, row) == "not allowed: tag air"; }) || t.run_out);
        if (order.empty() || order.back() != name) order.push_back(name);
    }
    const auto started = std::ranges::find(order, "start"), stopped = std::find(started, order.end(), "stop");
    JAGE_CHECK(order.front() == "idle" && started != order.end() && stopped != order.end() && order.back() == "idle");
    const auto start = std::ranges::find_if(cuts, [](const rw::Cut& cut) { return cut.what.starts_with("start"); });
    JAGE_CHECK(start != cuts.end() && start->what.find(", instead of idle, ") != std::string::npos);
    // of the ticks between the cuts the search is there too, and its answer is what played on
    std::size_t searched = 0;
    for (const rw::Tick& t : r.ticks) {
        if (!t.searched || t.cut) continue;
        ++searched;
        JAGE_CHECK(t.ranked && r.rows_of(t)[0].take == t.take && r.rows_of(t)[0].cost == t.cost);
    }
    JAGE_CHECK(searched > 60);
    rw::stop(c.world.id());
    JAGE_CHECK(!rw::recording(c.world.id()) && rw::figures(c.world.id()).empty());
}

JAGE_TEST(rewind, a_past_frame_is_drawn_bit_for_bit_as_it_was_and_the_next_tick_goes_on) {
    for (const bool bone_entities : {false, true}) {
        figure_assets();
        Course c(bone_entities), twin(bone_entities);
        rw::start(c.world.id());
        const std::vector<Kept> kept = drive(c, kStops), other = drive(twin, kStops);
        JAGE_CHECK(kept.size() == static_cast<std::size_t>(kStops) * 2 && same(kept.back().drawn, other.back().drawn));
        std::size_t wrong = 0, still = 0;
        for (std::size_t i = kept.size(); i-- > 0;) {
            rw::show(c.world.id(), kept[i].step, kept[i].alpha);
            an::present_world(c.world, 0.75f, 0);
            const Shown past = shown(c);
            wrong += same(past, kept[i].drawn) ? 0 : 1;
            still += i + 1 < kept.size() && same(past, kept.back().drawn) ? 1 : 0;
        }
        std::printf("    %zu of %zu past frames differ, %zu look like the last one\n", wrong, kept.size(), still);
        JAGE_CHECK(wrong == 0 && still < 200);
        // back to the present: what a world shows that was only paused
        rw::live(c.world.id());
        an::present_world(c.world, 0.75f, 0);
        an::present_world(twin.world, 0.75f, 0);
        JAGE_CHECK(!rw::shown(c.world.id()) && same(shown(c), shown(twin)));
        // a look back changes nothing of what comes
        rw::show(c.world.id(), 40, 0.25f);
        an::present_world(c.world, 0.75f, 0);
        const std::vector<Kept> on = drive(c, 20), twin_on = drive(twin, 20);
        JAGE_CHECK(same(on.back().drawn, twin_on.back().drawn) && ecs::world_hash(c.world) == ecs::world_hash(twin.world));
        rw::stop(c.world.id());
    }
}

JAGE_TEST(rewind, a_look_back_ends_in_the_live_pose_when_the_recording_stops_and_before_the_first_tick_reads_it) {
    const auto same_pose = [](const an::Pose& a, const an::Pose& b) { return !a.empty() && a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(an::Bone)) == 0; };
    for (const bool bone_entities : {false, true}) {
        figure_assets();
        Course c(bone_entities), twin(bone_entities);
        const auto both = [&](int ticks) { (void)drive(c, ticks); (void)drive(twin, ticks); };
        const auto look_back = [&] {
            rw::show(c.world.id(), 70, 0.25f);
            for (Course* paused : {&c, &twin}) an::present_world(paused->world, 0.75f, 0);
            JAGE_CHECK(!same(shown(c), shown(twin)));
        };
        rw::start(c.world.id());
        both(120);
        // code that asks for a bone gets the live one, during the look back and in the first tick after it
        look_back();
        JAGE_CHECK(same_pose(an::last_pose(c.world, c.figure), an::last_pose(twin.world, twin.figure)));
        c.step();
        twin.step();
        JAGE_CHECK(same_pose(an::last_pose(c.world, c.figure), an::last_pose(twin.world, twin.figure)) && same(shown(c), shown(twin)));
        both(1);
        // the recording is switched off while a past frame is shown
        look_back();
        rw::live(c.world.id());
        rw::stop(c.world.id());
        an::present_world(c.world, 0.75f, 0);
        an::present_world(twin.world, 0.75f, 0);
        JAGE_CHECK(same(shown(c), shown(twin)));
        both(20);
        JAGE_CHECK(same(shown(c), shown(twin)) && ecs::world_hash(c.world) == ecs::world_hash(twin.world));
    }
}

JAGE_TEST(rewind, a_body_an_override_holds_by_half_stands_still_when_the_look_back_ends) {
    constexpr std::uint64_t kStride = 0x7d42;
    figure_assets();
    const an::Skeleton rig = matching_rig::biped();
    an::register_clip(kStride, matching_rig::take(&rig, "stride", 1, true, [](float) { return std::array<float, 2>{0, 0}; }, [](float) { return 0.0f; }, 0.8f));
    Course c(true);
    const ecs::Entity body = c.world.create<sc::Transform>();
    const std::vector<ecs::Entity> bones = bones_below(c.world, body);
    std::vector<ecs::Entity> named = c.bones;
    named.insert(named.end(), bones.begin(), bones.end());
    std::vector<std::string> names = rig.names;
    names.insert(names.end(), rig.names.begin(), rig.names.end());
    an::name_entities(c.world, named, names);
    rw::start(c.world.id());
    (void)drive(c, 90);
    const an::PoseClip held[]{{kStride, 0.25f}};
    JAGE_CHECK(an::set_pose_override(c.world, body, held, 0.5f));
    rw::show(c.world.id(), 70, 0.25f);
    an::present_world(c.world, 0.75f, 0);
    const auto leg = [&] {
        const auto& worlds = *an::presented(c.world).worlds;
        const auto it = worlds.find(bones[4].id());
        JAGE_CHECK(it != worlds.end());
        return it != worlds.end() ? it->second : an::Mat4{};
    };
    const an::Mat4 before = leg();
    c.step();
    const an::Mat4 after = leg();
    JAGE_CHECK(std::memcmp(&before, &after, sizeof before) == 0);
}

JAGE_TEST(rewind, a_clients_correction_leaves_what_was_kept_of_the_figures_it_does_not_predict) {
    figure_assets();
    ecs::World world;
    ecs::Entity own, other;
    for (ecs::Entity* e : {&own, &other}) {
        *e = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
        auto& matcher = *world.get<an::MotionMatcher>(*e);
        matcher.database.id = matching_rig::kDatabase;
        matcher.tag_mask = matching_rig::kGround;
    }
    (void)world.set(own, jage::replication::Simulated{});
    rw::start(world.id());
    for (int i = 0; i < 60; ++i) an::tick_world(world, static_cast<double>(kTick));
    an::tick_world(world, static_cast<double>(kTick), true);
    an::tick_world(world, static_cast<double>(kTick));
    const std::vector<rw::Figure> kept = rw::figures(world.id());
    JAGE_CHECK(kept.size() == 2);
    for (const rw::Figure& f : kept) JAGE_CHECK(f.ticks == (f.entity == own ? 62u : 61u));
    rw::stop(world.id());
}

JAGE_TEST(rewind, slow_motion_and_changing_databases_stay_inside_the_bound) {
    figure_assets();
    constexpr std::uint64_t kDatabases = 90;
    for (std::uint64_t d = 0; d < kDatabases; ++d) an::register_pose_database(0x9000 + d, matching_rig::database());
    Course c(false);
    rw::start(c.world.id(), 1);
    // a twentieth of the speed: twenty frames a tick, and another database in each
    for (int i = 0; i < static_cast<int>(kDatabases); ++i) {
        c.world.get<an::MotionMatcher>(c.figure)->database.id = 0x9000 + static_cast<std::uint64_t>(i);
        c.step();
        for (int f = 0; f < 20; ++f) an::present_world(c.world, static_cast<float>(f) / 20, kTick / 20);
    }
    const rw::Recording r = recorded(c, false);
    std::printf("    %zu ticks, %zu databases, %zu frames\n", r.ticks.size(), r.databases.size(), r.frames.size());
    JAGE_CHECK(r.ticks.size() == 60 && r.databases.size() == 60 && r.frames.size() >= 4 * 60 && r.frames.size() <= 6 * 60);
    JAGE_CHECK(r.frames.back().step == kDatabases && r.frames.back().alpha == 0.95f);
    rw::Recording back;
    std::string error;
    JAGE_CHECK(rw::read(rw::write(r), back, error) && back.frames.size() == r.frames.size());
    rw::stop(c.world.id());
}

// Bug: after an edit that moved the states of a running graph the ticks before it showed the names of other states.
JAGE_TEST(rewind, an_edit_that_moves_the_states_of_a_graph_leaves_no_tick_with_a_wrong_name) {
    figure_assets();
    constexpr std::uint64_t kGraph = 0x9100, kAvatar = 0x9101;
    an::Avatar avatar;
    avatar.name = "figure";
    avatar.skeleton = matching_rig::biped();
    an::register_avatar(kAvatar, avatar);
    const auto graph = [](const std::string& states) {
        an::Graph g;
        jage::core::json::Value v;
        jage::core::json::ParseError error;
        std::vector<std::string> issues;
        JAGE_CHECK(jage::core::json::parse(R"({"format":"jage-anim-graph","name":"g","layers":[{"name":"Base","machine":{"name":"Base","default":"Stand","states":[)" + states +
                                              R"(]}},{"name":"Arms","weight":0.5,"enabled":false,"machine":{"name":"Arms","default":"Rest","states":[{"name":"Rest"}]}}]})", v, error));
        JAGE_CHECK(an::graph_from_json(v, g, issues) && issues.empty());
        return g;
    };
    an::register_graph(kGraph, graph(R"({"name":"Stand"})"));
    ecs::World world;
    const ecs::Entity e = world.create<sc::Transform, an::Animator>();
    world.get<an::Animator>(e)->graph.id = kGraph;
    world.get<an::Animator>(e)->avatar.id = kAvatar;
    rw::start(world.id());
    const auto run = [&] { for (int i = 0; i < 20; ++i) an::tick_world(world, static_cast<double>(kTick)); };
    const auto kept = [&](std::size_t ticks) {
        rw::Recording r;
        JAGE_CHECK(rw::snapshot(world.id(), e, r) && r.ticks.size() == ticks);
        for (const rw::Tick& t : r.ticks) JAGE_CHECK(t.layer_count == 2 && t.layers[1].weight == 0);  // off, it shows nothing
        for (const rw::Tick& t : r.ticks) JAGE_CHECK(t.layers[0].state >= 0 && r.layers[0].states[static_cast<std::size_t>(t.layers[0].state)] == "Stand");
    };
    run();
    an::change_graph(world, kGraph, graph(R"({"name":"Stand","speed":0.5})"));
    run();
    kept(40);
    an::change_graph(world, kGraph, graph(R"({"name":"Look"},{"name":"Stand"})"));
    run();
    kept(20);
    rw::stop(world.id());
}

JAGE_TEST(rewind, a_figure_with_a_broken_bone_can_be_handed_over) {
    figure_assets();
    Course c(false);
    rw::start(c.world.id());
    (void)drive(c, 90);
    rw::Recording r = recorded(c, true);
    rw::stop(c.world.id());
    const float none = std::numeric_limits<float>::quiet_NaN();
    r.placed[r.placed.size() / 2].t.y = none;
    r.placed[r.placed.size() / 2].r.w = std::numeric_limits<float>::infinity();
    r.ticks[70].asked[1].position.x = none;
    r.ticks[70].cost = none;
    const std::vector<std::uint8_t> bytes = rw::write(r);
    rw::Recording back;
    std::string error;
    JAGE_CHECK(rw::read(bytes, back, error) && rw::write(back) == bytes);
    JAGE_CHECK(std::isnan(back.placed[r.placed.size() / 2].t.y) && !rw::describe(back, 70).empty());
}

JAGE_TEST(rewind, the_simulation_is_the_same_with_and_without_the_recording) {
    figure_assets();
    Course off(true), on(true), marked(true);
    rw::start(on.world.id());
    rw::start(marked.world.id());
    // the mark is data of the scene: the world that holds it is compared with one that holds it too
    Course marked_off(true);
    for (Course* c : {&marked, &marked_off}) (void)c->world.set(c->figure, an::AnimationWatch{true, 2});
    std::size_t differ = 0;
    for (int i = 0; i < kStops; ++i) {
        for (Course* c : {&off, &on, &marked, &marked_off}) (void)drive(*c, 1);
        differ += ecs::world_hash(off.world) != ecs::world_hash(on.world) || ecs::world_hash(marked.world) != ecs::world_hash(marked_off.world);
    }
    JAGE_CHECK(differ == 0);
    const std::vector<rw::Figure> kept = rw::figures(marked.world.id());
    JAGE_CHECK(kept.size() == 1 && kept[0].marked && kept[0].ticks == 120 && kept[0].frames == 240 && std::lround(kept[0].seconds * 60) == 120);
    rw::stop(on.world.id());
    rw::stop(marked.world.id());
}

JAGE_TEST(rewind, the_marks_of_the_feet_lie_on_the_ground_they_were_probed_for) {
    constexpr float kStep = 0.1f;
    figure_assets();
    Course c(false);
    auto feet = an::FootPlacement{};
    feet.foot_height = 0;
    (void)c.world.set(c.figure, feet);
    // the left foot walks on a kerb, the right one on the road
    an::set_ground_probe([](an::Vec3 from, an::Vec3 to, an::Vec3& hit, an::Vec3& normal) {
        const float y = from.x > 0 ? kStep : 0.0f;
        if (from.y < y || to.y > y) return false;
        hit = {from.x, y, from.z};
        normal = {0, 1, 0};
        return true;
    });
    rw::start(c.world.id());
    (void)drive(c, kStands + 20);
    const rw::Recording r = recorded(c, false);
    an::set_ground_probe({});
    rw::stop(c.world.id());
    float off = 0;
    an::Pose model;
    for (std::size_t f = 2; f < r.frames.size(); ++f) {
        r.pose(f, model);
        off = std::max({off, std::abs(rw::under_foot(r, r.frames[f], model, 0).y - kStep), std::abs(rw::under_foot(r, r.frames[f], model, 1).y)});
    }
    std::printf("    %zu frames, a mark lies %.4f m off its ground at most\n", r.frames.size(), static_cast<double>(off));
    JAGE_CHECK(r.frames.size() > 40 && off < 0.001f);
}

JAGE_TEST(rewind, a_file_needs_neither_the_project_nor_the_machine_that_wrote_it) {
    figure_assets();
    Course c(false);
    rw::start(c.world.id(), 2);  // the stop and what follows it
    (void)drive(c, kStops);
    rw::Recording r = recorded(c, true);
    r.engine = "test";
    rw::stop(c.world.id());
    an::reset_system();
    const std::vector<std::uint8_t> bytes = rw::write(r);
    rw::Recording back;
    std::string error;
    JAGE_CHECK(rw::read(bytes, back, error) && error.empty());
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(back.databases.empty() && rw::write(back) == bytes);
    const auto words = [](const rw::Recording& from) {
        std::string all;
        for (const rw::Cut& cut : rw::cuts(from)) all += cut.what + "\n" + cut.why + "\n";
        for (std::size_t i = 0; i < from.ticks.size(); ++i) {
            for (const rw::Fact& f : rw::describe(from, i)) all += f.label + ": " + f.text + "\n";
            for (const rw::Ranked& row : from.rows_of(from.ticks[i])) all += rw::row_text(from, from.ticks[i], row) + "\n";
        }
        return all;
    };
    JAGE_CHECK(words(back) == words(r));
    an::Pose was, is;
    std::size_t differ = 0;
    for (std::size_t f = 0; f < r.frames.size(); ++f) {
        r.pose(f, was);
        back.pose(f, is);
        differ += was.empty() || was.size() != is.size() || std::memcmp(was.data(), is.data(), was.size() * sizeof(an::Bone)) != 0 || std::memcmp(&r.frames[f].root, &back.frames[f].root, sizeof(an::Mat4)) != 0;
    }
    JAGE_CHECK(back.frames.size() == r.frames.size() && differ == 0);
    if (const char* folder = std::getenv("JAGE_REWIND_OUT"); folder != nullptr) JAGE_CHECK(jage::platform::write_file(std::string(folder) + "/course.animrewind", bytes));

    // a file another machine wrote: this one reads the same words and the same poses out of it
    std::vector<std::uint8_t> foreign;
    JAGE_CHECK(jage::platform::read_file(JAGE_ANIMATION_FIXTURES "/course.animrewind", foreign) && rw::read(foreign, back, error));
    const std::string text = words(back);
    const std::uint64_t said = jage::core::xxh64(text.data(), text.size(), 0), posed = jage::core::xxh64(back.placed.data(), back.placed.size() * sizeof(rw::Placed), 0);
    std::printf("    %zu bytes, words %016llx, poses %016llx\n", foreign.size(), static_cast<unsigned long long>(said), static_cast<unsigned long long>(posed));
    // it is a file of the first version; written again it is one of the present and says the same
    rw::Recording again;
    JAGE_CHECK(rw::read(rw::write(back), again, error) && words(again) == text && again.placed.size() == back.placed.size() && std::memcmp(again.placed.data(), back.placed.data(), back.placed.size() * sizeof(rw::Placed)) == 0);
    JAGE_CHECK(said == 0xaa50ff0f35c4ef7aull && posed == 0xe73d36954f2a1554ull);

    // no damage gets past the reader
    for (std::size_t n = 0; n < bytes.size(); n += 1 + n / 64) JAGE_CHECK(!rw::read(std::span(bytes).first(n), back, error) && !error.empty() && back.frames.empty());
    std::vector<std::uint8_t> hurt = bytes;
    for (std::size_t n = 0; n < bytes.size(); n += 1 + n / 256) {
        hurt[n] ^= 0xFFu;
        if (rw::read(hurt, back, error)) (void)words(back);
        hurt[n] = bytes[n];
    }
    hurt[8] = 9;
    JAGE_CHECK(!rw::read(hurt, back, error) && error.find("newer engine") != std::string::npos);
}

JAGE_TEST(rewind, thirty_seconds_of_a_figure_take_a_few_megabytes) {
    // the neutral figure with the bone count of a game's: 65
    constexpr std::size_t kBones = 65;
    matching_rig::register_assets();
    an::Skeleton rig = matching_rig::biped();
    for (std::size_t b = rig.names.size(); b < kBones; ++b) {
        rig.names.push_back("Extra" + std::to_string(b));
        rig.parents.push_back(3);
        rig.rest.push_back({{0.01f * static_cast<float>(b), 0, 0}, {}, {1, 1, 1}});
    }
    an::Avatar avatar;
    avatar.name = "figure";
    avatar.skeleton = rig;
    an::register_avatar(0x7d42, avatar);
    constexpr int kTicks = 1800;
    for (const int figures : {1, 20}) {
        double ns[2][2]{};
        std::size_t bytes = 0, file = 0;
        for (const int records : {0, 1, 0, 1}) {  // the first pair warms the caches up
            Course way(false);
            ecs::World world;
            std::vector<ecs::Entity> all;
            for (int i = 0; i < figures; ++i) {
                const ecs::Entity e = world.create<sc::Transform, an::Animator, an::MotionMatcher>();
                world.get<an::Animator>(e)->avatar.id = 0x7d42;
                auto& matcher = *world.get<an::MotionMatcher>(e);
                matcher.database.id = matching_rig::kDatabase;
                matcher.tag_mask = matching_rig::kGround;
                (void)world.set(e, an::AnimationWatch{});
                all.push_back(e);
            }
            if (records == 1) rw::start(world.id());
            double tick = 0, frame = 0;
            for (int i = 0; i < kTicks; ++i) {
                way.step();
                for (const ecs::Entity e : all) {
                    world.get<an::MotionMatcher>(e)->trajectory = way.world.get_read<an::MotionMatcher>(way.figure)->trajectory;
                    *world.get<sc::Transform>(e) = *way.world.get_read<sc::Transform>(way.figure);
                }
                const auto t0 = jage::core::now();
                an::tick_world(world, static_cast<double>(kTick));
                const auto t1 = jage::core::now();
                an::present_world(world, 1, kTick);
                tick += static_cast<double>(t1 - t0);
                frame += static_cast<double>(jage::core::now() - t1);
            }
            ns[records][0] = tick / kTicks;
            ns[records][1] = frame / kTicks;
            if (records == 0) continue;
            const std::vector<rw::Figure> kept = rw::figures(world.id());
            JAGE_CHECK(kept.size() == static_cast<std::size_t>(figures));
            bytes = 0;
            for (const rw::Figure& f : kept) {
                JAGE_CHECK(f.ticks == static_cast<std::size_t>(kTicks) && f.frames == static_cast<std::size_t>(kTicks));
                bytes += f.bytes;
            }
            rw::Recording r;
            JAGE_CHECK(rw::snapshot(world.id(), all.back(), r) && r.bones.size() == kBones);
            rw::rank_all(r);
            file = rw::write(r).size();
            rw::stop(world.id());
        }
        std::printf("    %d figures of %zu bones, 30 s at 60 frames a second: %zu bytes, one's file %zu; a tick %.0f ns without, %.0f ns with; a frame %.0f ns without, %.0f ns with\n", figures, kBones, bytes, file, ns[0][0],
                    ns[1][0], ns[0][1], ns[1][1]);
        const auto each = static_cast<std::size_t>(kTicks) * kBones * sizeof(rw::Placed) * static_cast<std::size_t>(figures);
        JAGE_CHECK(bytes > each && bytes < 2 * each);
    }
}
