#include "jage/sequencer/evaluator.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace {
namespace seq = jage::sequencer;
namespace json = jage::core::json;
using jage::schema::Kind;

struct Log {
    std::string calls;
    std::int64_t local = 0;
    bool skipped = false;
};

void record(const seq::ActionCall& call, void*) {
    auto& log = *static_cast<Log*>(call.context.user);
    log.calls += call.phase == seq::Phase::Enter ? '+' : call.phase == seq::Phase::Exit ? '-' :
                 call.phase == seq::Phase::Update ? '=' : call.args.find("label")->as_string()[0];
    log.local = call.local_ns;
    log.skipped = call.skipped;
}

const seq::Parameter label[] = {{"label", Kind::StringId, "A", "A marker."}};
JAGE_SEQUENCE_ACTION("test.mark", label, seq::Shape::Instant, seq::Tier::Presentation, true, true, record);
JAGE_SEQUENCE_ACTION("test.span", {}, seq::Shape::Span, seq::Tier::Presentation, false, false, record);

JAGE_TEST(registry, runtime_sources_are_atomic_owned_and_revocable) {
    std::string name = "game.play";
    seq::ActionDecl group[] = {{name, label}, {"test.mark", {}}};
    const auto errors = jage::core::diagnostic_counts().error;
    JAGE_CHECK(!seq::add_action_source("bad", group, record));
    JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
    JAGE_CHECK(!seq::find_action(name));
    group[1].name = "game.next";
    JAGE_CHECK(seq::add_action_source("unit", group, record, nullptr, seq::Source::Managed));
    name[0] = 'z';
    const auto action = seq::find_action("game.play");
    JAGE_CHECK(action && action->source == "unit" && action->origin == seq::Source::Managed);
    Log log;
    seq::Evaluator evaluator;
    const seq::ActionClip clips[] = {{1, 5, 5, "game.play"}};
    JAGE_CHECK(evaluator.prepare({}, clips));
    evaluator.evaluate({-1, 5}, {&log});
    JAGE_CHECK(log.calls == "A");
    JAGE_CHECK(seq::remove_action_source("unit"));
    JAGE_CHECK(!seq::find_action("game.play") && !seq::find_action("game.next"));
    evaluator.evaluate({-1, 5}, {&log});
    JAGE_CHECK(log.calls == "A");
    JAGE_CHECK(seq::add_action_source("unit", group, record));
    JAGE_CHECK(seq::remove_action_source("unit"));
}

JAGE_TEST(registry, missing_actions_warn_once_and_arguments_are_checked_before_play) {
    seq::Evaluator player;
    const seq::ActionClip clips[] = {{2, 0, 0, "missing"}, {1, 0, 0, "test.mark"}, {3, 5, 5, "missing"}};
    const auto warnings = jage::core::diagnostic_counts().warning;
    JAGE_CHECK(player.prepare({}, clips));
    Log log;
    player.evaluate({-1, 0}, {&log});
    player.evaluate({0, 6}, {&log});
    JAGE_CHECK(log.calls == "A");
    JAGE_CHECK(jage::core::diagnostic_counts().warning == warnings + 1);
    const seq::ActionClip bad[] = {{1, 3, 3, "test.mark", json::Object{{"label", 42}}}, {2, 3, 6, "test.mark"}, {3, 4, 4, "test.mark"}};
    const auto skipped = jage::core::diagnostic_counts().warning;
    JAGE_CHECK(player.prepare({}, bad));
    Log rest;
    player.evaluate({-1, 8}, {&rest});
    JAGE_CHECK(rest.calls == "A" && jage::core::diagnostic_counts().warning == skipped + 2);
}

JAGE_TEST(registry, validation_names_each_mis_shaped_clip_of_a_declared_action) {
    seq::Document doc;
    std::string error;
    JAGE_CHECK(seq::load_document(R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":30,"tracks":[
        {"id":1,"type":"action","clips":[{"start_ns":5,"action":"test.mark","args":{"label":7}},
        {"start_ns":6,"end_ns":9,"action":"test.mark"},{"start_ns":10,"action":"test.mark"},{"start_ns":11,"action":"unknown"}]}]})",
        "issues.sequence.json", doc, error));
    const auto issues = seq::action_issues(doc);
    JAGE_CHECK(issues.size() == 2 && issues[0].starts_with("track 1 clip 0") && issues[1].starts_with("track 1 clip 1"));
}

JAGE_TEST(registry, seek_skip_and_preview_cross_the_right_edges) {
    Log log;
    seq::Evaluator player;
    const seq::ActionClip clips[] = {
        {3, 20, 20, "test.mark", json::Object{{"label", "C"}}},
        {2, 10, 10, "test.mark", json::Object{{"label", "B"}}},
        {1, 10, 10, "test.mark", json::Object{{"label", "A"}}, true},
        {4, 3, 15, "test.span"},
        {5, 12, 12, "signal", json::Object{{"name", "cue"}, {"payload", "ship"}}, false, true}
    };
    JAGE_CHECK(player.prepare({}, clips));
    const seq::Context context{&log, [](void* user, std::string_view name, std::string_view payload) {
        if (name == "cue" && payload == "ship") static_cast<Log*>(user)->calls += 'S';
    }};
    player.evaluate({-1, 10, seq::Move::Seek}, context);
    JAGE_CHECK(log.calls == "+A=" && log.local == 7);
    player.evaluate({10, 22, seq::Move::Skip}, context);
    JAGE_CHECK(log.calls == "+A=S-C" && log.skipped);
    player.evaluate({22, 22, seq::Move::Skip}, context);
    JAGE_CHECK(log.calls == "+A=S-C");
    log.calls.clear();
    player.evaluate({-1, 22, seq::Move::Preview}, context);
    JAGE_CHECK(log.calls == "ABC");
    log.calls.clear();
    player.evaluate({-1, 22}, context);
    player.evaluate({22, 0}, context);
    JAGE_CHECK(log.calls == "+ABS-C");
}

JAGE_TEST(registry, simulation_actions_bind_typed_parameters_and_stay_out_of_preview) {
    const seq::Parameter fields[] = {
        {"label", Kind::StringId, "B", "Label."},
        {"count", Kind::U8, 1, "Count."},
        {"actor", Kind::EntityRef, nullptr, "Actor binding."},
        {"asset", Kind::AssetRef, "0123456789abcdef", "Asset."},
        {"mode", Kind::Enum, "on", "Mode.", {"on", "off"}}
    };
    const seq::ActionDecl group[] = {{"test.fixed", fields, seq::Shape::Instant, seq::Tier::Simulation}};
    JAGE_CHECK(seq::add_action_source("simulation", group, record));
    const auto action = seq::find_action("test.fixed");
    JAGE_CHECK(action);
    if (!action) return;
    json::Value args(json::Object{{"actor", "door"}});
    json::Value output;
    std::string error;
    JAGE_CHECK(seq::bind_arguments(*action, args, output, error));
    JAGE_CHECK(output.as_object().size() == 5);
    for (const auto& [key, invalid] : json::Object{{"count", -1}, {"count", 256}, {"actor", ""}, {"asset", "invalid"},
                                                  {"mode", "unknown"}, {"unknown", 1}}) {
        auto wrong = args;
        wrong.set(key, invalid);
        JAGE_CHECK(!seq::bind_arguments(*action, wrong, output, error));
    }
    const seq::ActionClip clips[] = {{1, 0, 0, "test.fixed", args}};
    seq::Evaluator evaluator;
    JAGE_CHECK(evaluator.prepare({}, clips));
    Log log;
    seq::Context ctx{&log};
    evaluator.evaluate({-1, 0}, ctx);
    ctx.tier = seq::Tier::Simulation;
    evaluator.evaluate({-1, 0, seq::Move::Preview}, ctx);
    JAGE_CHECK(log.calls.empty());
    evaluator.evaluate({-1, 0}, ctx);
    JAGE_CHECK(log.calls == "B");
    JAGE_CHECK(seq::remove_action_source("simulation"));
}

void custom(const seq::TrackFrame& frame) {
    auto& log = *static_cast<Log*>(frame.context.user);
    log.local = frame.move.to_ns;
    log.calls += 'X';
}
JAGE_SEQUENCE_TRACK("test.custom", "Test the registry.", custom);

JAGE_TEST(registry, registered_state_tracks_are_sampled_at_the_destination_without_allocating) {
    namespace tw = jage::tween;
    tw::KeyTrack keys;
    const tw::TrackKey k[] = {{0, tw::value(2)}, {100, tw::value(6)}};
    JAGE_CHECK(keys.assign(Kind::F32, k));
    const seq::StateTrack tracks[] = {{2, "test.custom"}, {1, "property", &keys}};
    seq::Evaluator player;
    JAGE_CHECK(player.prepare(tracks, {}));
    Log log;
    log.calls.reserve(32);
    seq::Context ctx{&log};
    ctx.state = [](const seq::TrackFrame& frame, tw::Value value) {
        if (frame.id == 1 && value.v[0] == 3) static_cast<Log*>(frame.context.user)->calls += 'P';
    };
    jage::test_alloc::start();
    player.evaluate({0, 25}, ctx);
    player.evaluate({50, 25, seq::Move::Seek}, ctx);
    const auto alloc = jage::test_alloc::stop();
    JAGE_CHECK(alloc.thread_count == 0 && log.calls == "PXPX" && log.local == 25);
}
}  // namespace

int main(int argc, char** argv) { return jage::test::run(argc, argv); }
