#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/renderer/components.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
using namespace jage;
using core::json::Object;
using core::json::Value;
namespace ed = editor;
namespace seq = sequencer;

constexpr std::string_view sequence = R"({
    "format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
    "bindings":[{"kind":"runtime","name":"ship"}],"markers":[{"name":"launch","t":500000000}],
    "tracks":[
        {"id":1,"type":"transform","target":"ship","position":[{"t":0,"v":[0,0,0]},{"t":1000000000,"v":[10,0,0]}]},
        {"id":2,"type":"action","clips":[{"action":"test.author","start_ns":0},
            {"action":"test.game","start_ns":0,"end_ns":1000000000},
            {"action":"signal","start_ns":1,"args":{"name":"go"},"on_seek":"fire"}]},
        {"id":3,"type":"property","target":"ship","path":"Light.intensity","keys":[{"t":0,"v":17},{"t":1000000000,"v":37}]}]})";

int authored = 0, game = 0;
void author(const seq::ActionCall&, void*) { ++authored; }
void unsafe(const seq::ActionCall&, void*) { ++game; }
JAGE_SEQUENCE_ACTION("test.author", {}, seq::Shape::Instant, seq::Tier::Presentation, false, true, author);
JAGE_SEQUENCE_ACTION("test.game", {}, seq::Shape::Span, seq::Tier::Presentation, false, false, unsafe);

struct Preview {
    test::TempDir dir{"sequence-preview", false};
    ed::Session s;
    std::string ship;
    bool start() {
        std::string error;
        s.autosave_enabled = false;
        if (!scene::Project::create(dir.path(), "preview", error) ||
            !platform::write_text(platform::join(dir.path(), "assets/open.sequence.json"), sequence) ||
            !s.open_project(dir.path(), error) || !s.open_scene("main", error)) return false;
        const auto created = s.run("entity.create", Object{{"name", "Ship"}});
        if (!created.ok) return false;
        ship = created.value.find("created")->as_string();
        return s.run("component.add", Object{{"id", ship}, {"type", "Transform"}}).ok &&
               s.run("component.add", Object{{"id", ship}, {"type", "Light"}, {"value", Object{{"$v", 2}, {"intensity", 9}}}}).ok;
    }
    Value open() const { return Object{{"op", "open"}, {"path", "open.sequence.json"}, {"bindings", Object{{"ship", ship}}}}; }
    ed::CommandResult op(std::string_view name) { return s.run("sequence.preview", Object{{"op", name}}); }
    std::int64_t time() {
        const auto r = s.run("sequence.status");
        return r.ok && r.value.find("time_ns") ? r.value.find("time_ns")->as_int() : -1;
    }
};

JAGE_TEST(sequencer, scrub_evaluates_only_safe_actions_and_preserves_the_document) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    auto& s = p.s;
    std::string error;
    auto& initial = ed::edit_mirror(s);
    JAGE_CHECK(initial.sync(error));
    const auto* light = initial.world()->get_read<renderer::Light>(initial.entity(scene::LocalId::parse(p.ship)));
    JAGE_CHECK(light && light->intensity == 9);
    const auto& d = *s.active();
    const auto hash = d.doc->content_hash();
    const auto steps = d.undo->undo_count();
    const auto dirty = d.dirty;
    game = authored = 0;
    const auto opened = s.run("sequence.preview", p.open());
    JAGE_CHECK(opened.ok && authored == 1 && game == 0);
    if (!opened.ok) return;
    JAGE_CHECK(opened.value.find("actions") && opened.value.find("actions")->as_array().size() == 3);
    JAGE_CHECK(opened.value.find("markers") && opened.value.find("markers")->as_array().size() == 1);
    auto& mirror = ed::edit_mirror(s);
    const auto world = mirror.world()->id();
    const auto ship = mirror.entity(scene::LocalId::parse(p.ship));
    JAGE_CHECK(s.run("sequence.preview", Object{{"op", "seek"}, {"time_ns", 500000000}}).ok);
    JAGE_CHECK(p.time() == 500000000 && seq::Stage::of(*mirror.world()).world_matrix(ship).m[12] == 5);
    const auto* lamp = mirror.world()->get_read<renderer::Light>(ship);
    JAGE_CHECK(lamp && lamp->intensity == 27);
    JAGE_CHECK(p.op("play").ok);
    s.tick(0.125f);
    JAGE_CHECK(p.time() == 625000000 && !s.playing());
    JAGE_CHECK(p.op("pause").ok);
    s.tick(0.125f);
    JAGE_CHECK(p.time() == 625000000 && game == 0);
    JAGE_CHECK(!s.run("sequence.preview", Object{{"op", "seek"}, {"time_ns", -1}}).ok);
    JAGE_CHECK(!s.run("sequence.preview", Object{{"op", "open"}, {"path", "../bad.sequence.json"}}).ok);
    JAGE_CHECK(p.time() == 625000000 && p.op("stop").ok);
    JAGE_CHECK(game == 0 && ed::edit_mirror(s).world() && ed::edit_mirror(s).world()->id() != world);
    auto& restored = ed::edit_mirror(s);
    const auto* original = restored.world()->get_read<renderer::Light>(restored.entity(scene::LocalId::parse(p.ship)));
    JAGE_CHECK(original && original->intensity == 9);
    JAGE_CHECK(hash == d.doc->content_hash() && steps == d.undo->undo_count() && dirty == d.dirty);
    JAGE_CHECK(!p.op("play").ok);
}

JAGE_TEST(sequencer, play_world_accepts_frame_steps_without_rounding_drift) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    std::string error;
    JAGE_CHECK(p.s.play(error));
    if (!p.s.playing()) return;
    game = 0;
    const auto opened = p.s.run("sequence.preview", p.open());
    JAGE_CHECK(opened.ok && game > 0);
    if (!opened.ok) return;
    JAGE_CHECK(p.op("step").ok && p.time() == 33333333);
    JAGE_CHECK(p.op("step").ok && p.time() == 66666666);
    for (int i = 2; i < 15; ++i) JAGE_CHECK(p.op("step").ok);
    JAGE_CHECK(p.time() == 500000000);
    JAGE_CHECK(p.s.run("sequence.preview", Object{{"op", "step"}, {"frames", -15}}).ok && p.time() == 0);
    JAGE_CHECK(p.op("stop").ok);
    p.s.stop();
}

constexpr std::string_view held = R"({
    "format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
    "tracks":[{"id":1,"type":"wait","clips":[{"start_ns":300000000,"condition":"custom","name":"hatch"}]}]})";

JAGE_TEST(sequencer, an_edit_preview_passes_waits_and_a_play_preview_releases_them) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    JAGE_CHECK(platform::write_text(platform::join(p.dir.path(), "assets/held.sequence.json"), held));
    const Value open(Object{{"op", "open"}, {"path", "held.sequence.json"}});
    JAGE_CHECK(p.s.run("sequence.preview", open).ok && p.op("play").ok);
    p.s.tick(0.5f);
    JAGE_CHECK(p.time() == 500000000);
    JAGE_CHECK(p.op("stop").ok);
    std::string error;
    JAGE_CHECK(p.s.play(error));
    if (!p.s.playing()) return;
    JAGE_CHECK(p.s.run("sequence.preview", open).ok && p.op("play").ok);
    for (int i = 0; i < 30; ++i) p.s.tick(1.0f / 30);
    JAGE_CHECK(p.time() == 300000000);
    JAGE_CHECK(!p.s.run("sequence.preview", Object{{"op", "release"}, {"name", "door"}}).ok);
    JAGE_CHECK(p.s.run("sequence.preview", Object{{"op", "release"}, {"name", "hatch"}}).ok);
    for (int i = 0; i < 3; ++i) p.s.tick(1.0f / 30);
    JAGE_CHECK(p.time() > 300000000);
    JAGE_CHECK(p.op("stop").ok);
    p.s.stop();
}

JAGE_TEST(sequencer, closing_a_preview_of_a_running_director_resumes_it) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    p.s.assets()->scan();
    const auto asset = p.s.assets()->find_path("open.sequence.json");
    const auto host = p.s.run("entity.create", Object{{"name", "Director"}});
    if (!asset || !host.ok) { JAGE_CHECK(false); return; }
    const auto director = host.value.find("created")->as_string();
    JAGE_CHECK(p.s.run("component.add", Object{{"id", director}, {"type", "SequenceDirector"},
                                                {"value", Object{{"sequence", asset->id.str()}, {"play_on_start", true}}}}).ok);
    std::string error;
    JAGE_CHECK(p.s.play(error));
    if (!p.s.playing() || !p.s.world()) return;
    p.s.tick(1.0f / 60);
    auto& stage = seq::Stage::of(*p.s.world());
    const auto live = stage.playing_director(p.s.play_entity(scene::LocalId::parse(director)));
    JAGE_CHECK(live.valid() && stage.state(live) == seq::State::Playing);
    JAGE_CHECK(p.s.run("sequence.preview", Object{{"op", "open"}, {"director", director}}).ok);
    JAGE_CHECK(stage.state(live) == seq::State::Paused);
    JAGE_CHECK(p.op("stop").ok && stage.state(live) == seq::State::Playing);
    p.s.stop();
}

// nod.sequence.json: the ship's joint hip, whose id this returns, moves four units along x in a second.
std::string nod(Preview& p) {
    const auto made = p.s.run("entity.create", Object{{"name", "hip"}, {"parent", p.ship}});
    if (!made.ok) return {};
    const auto joint = made.value.find("created")->as_string();
    JAGE_CHECK(p.s.run("component.add", Object{{"id", joint}, {"type", "Transform"}}).ok);
    const auto asset = [&](const char* name, const std::string& text) {
        return platform::write_text(platform::join(p.dir.path(), std::string("assets/") + name), text);
    };
    JAGE_CHECK(asset("nod.clip.json", R"({"format":"jage-clip","version":1,"name":"Nod","duration":1,"sample_rate":30,
        "bones":[{"bone":"hip","t":[[[0,0,4,4],[1,4,4,4]],[[0,0,0,0]],[[0,0,0,0]]]}]})"));
    p.s.assets()->scan();
    const auto clip = p.s.assets()->find_path("nod.clip.json");
    if (!clip) return {};
    JAGE_CHECK(asset("nod.sequence.json", R"({"format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,
        "bindings":[{"kind":"runtime","name":"ship"}],"tracks":[{"id":1,"type":"animation","target":"ship","clips":[
            {"start_ns":0,"end_ns":1000000000,"clip":")" + clip->id.str() + R"("}]}]})"));
    return joint;
}

JAGE_TEST(sequencer, an_edit_preview_poses_an_actor_by_the_names_of_its_scene_joints) {
    Preview p;
    const auto joint = p.start() ? nod(p) : std::string{};
    if (joint.empty()) { JAGE_CHECK(false); return; }
    const auto opened = p.s.run("sequence.preview", Object{{"op", "open"}, {"path", "nod.sequence.json"}, {"time_ns", 500000000},
                                                           {"bindings", Object{{"ship", p.ship}}}});
    test::check(opened.ok, opened.error);
    if (!opened.ok) return;
    auto& mirror = ed::edit_mirror(p.s);
    const auto hip = mirror.entity(scene::LocalId::parse(joint));
    const float x = seq::Stage::of(*mirror.world()).world_matrix(hip).m[12];
    std::printf("    the joint stands at x %.3f, 2 expected\n", static_cast<double>(x));
    JAGE_CHECK(std::abs(x - 2) < 0.01f);
    JAGE_CHECK(p.op("stop").ok);
}

JAGE_TEST(sequencer, an_edit_preview_shows_the_asked_time_once_its_takes_are_read) {
    Preview p;
    const auto joint = p.start() ? nod(p) : std::string{};
    if (joint.empty()) { JAGE_CHECK(false); return; }
    const Object open{{"op", "open"}, {"path", "nod.sequence.json"}, {"time_ns", 500000000}, {"bindings", Object{{"ship", p.ship}}}};
    p.s.frame_loop = p.s.open_world_in_background = true;
    const jobs::ScopedStart pool{2};
    // the one worker that takes jobs beside the frame is busy
    std::atomic<bool> busy{false}, go{false};
    jobs::run({.fn = [&] {
        busy = true;
        for (const test::HangDeadline wait(60.0); !go && wait.open();) std::this_thread::yield();
        busy = false;
    }, .background = true});
    while (!busy) std::this_thread::yield();
    const auto ready = [&] {
        const auto r = p.s.run("sequence.status");
        return r.ok && r.value.find("ready")->as_bool();
    };
    const auto opened = p.s.run("sequence.preview", open);
    test::check(opened.ok, opened.error);
    JAGE_CHECK(!ready() && busy && p.time() == 500000000);
    JAGE_CHECK(p.s.run("sequence.preview", Object{{"op", "seek"}, {"time_ns", 250000000}}).ok);
    p.s.tick(0.01f);
    JAGE_CHECK(!ready() && p.time() == 250000000);
    go = true;
    const test::HangDeadline deadline(60.0);
    while (!ready() && deadline.open()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        p.s.tick(0.01f);
    }
    JAGE_CHECK(ready());
    auto& mirror = ed::edit_mirror(p.s);
    JAGE_CHECK(p.time() == 250000000);
    JAGE_CHECK(std::abs(seq::Stage::of(*mirror.world()).world_matrix(mirror.entity(scene::LocalId::parse(joint))).m[12] - 1) < 0.01f);
    JAGE_CHECK(p.op("stop").ok);
}

JAGE_TEST(sequencer, a_preview_skips_to_the_end_state) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    std::string error;
    for (const bool play : {false, true}) {
        if (play) JAGE_CHECK(p.s.play(error) && p.s.playing());
        JAGE_CHECK(p.s.run("sequence.preview", p.open()).ok);
        const auto skipped = p.op("skip");
        test::check(skipped.ok, skipped.error);
        JAGE_CHECK(skipped.ok && skipped.value.find("state")->as_string() == "finished" && p.time() == 1000000000);
        JAGE_CHECK(!p.op("skip").ok);
        JAGE_CHECK(p.op("stop").ok);
    }
    p.s.stop();
}

JAGE_TEST(sequencer, preview_and_status_are_editor_cli_and_mcp_commands) {
    Preview p;
    if (!p.start()) { JAGE_CHECK(false); return; }
    ed::McpServer server(p.s);
    for (std::string_view name : {"sequence.preview", "sequence.status"}) {
        const Value params = name == "sequence.preview" ? p.open() : Value(Object{});
        const Value rpc(Object{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                         {"params", Object{{"name", name}, {"arguments", params}}}});
        JAGE_CHECK(server.handle(core::json::write(rpc)).find(R"("isError":false)") != std::string::npos);
    }
    p.s.close_project();
    platform::ProcessResult result;
    const std::string_view open[] = {"edit", "sequence.preview", "--project", p.dir.path(), "--scene", "main",
                                     "op=open", "path=open.sequence.json"};
    const std::string_view status[] = {"edit", "sequence.status", "--project", p.dir.path(), "--scene", "main"};
    JAGE_CHECK(test::run_process(JAGE_CLI_BINARY, open, result));
    JAGE_CHECK(test::run_process(JAGE_CLI_BINARY, status, result));
}
}  // namespace
