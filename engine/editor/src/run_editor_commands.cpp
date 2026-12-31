#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/ecs/determinism.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/sim/run.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value manifest_json_value(const sim::RunManifest& m) {
    Object o;
    o.emplace_back("scenario", Value(m.scenario));
    o.emplace_back("seed", Value(std::to_string(m.seed)));
    o.emplace_back("params", m.params.is_null() ? Value(Object{}) : m.params);
    o.emplace_back("first_step", Value(static_cast<std::int64_t>(m.first_step)));
    o.emplace_back("last_step", Value(static_cast<std::int64_t>(m.last_step)));
    o.emplace_back("base_hz", Value(static_cast<std::int64_t>(m.base_hz)));
    o.emplace_back("input_steps", Value(static_cast<std::int64_t>(m.input_steps)));
    o.emplace_back("log_bytes", Value(static_cast<std::int64_t>(m.log_bytes)));
    o.emplace_back("keyframes", Value(static_cast<std::int64_t>(m.keyframes.size())));
    o.emplace_back("engine", Value(m.engine_version));
    o.emplace_back("final_hash", Value(ecs::hash_text(m.final_hash)));
    return Value(std::move(o));
}

Value differences_json(const sim::Replay& r) {
    Array a;
    for (const sim::VersionDifference& d : r.differences()) {
        Object o;
        o.emplace_back("what", Value(d.what));
        o.emplace_back("recorded", Value(d.recorded));
        o.emplace_back("current", Value(d.current));
        a.emplace_back(Value(std::move(o)));
    }
    return Value(std::move(a));
}

Value replay_json(sim::Replay& r) {
    Object o;
    o.emplace_back("step", Value(static_cast<std::int64_t>(r.simulation() != nullptr ? r.simulation()->step() : r.first_step())));
    o.emplace_back("first_step", Value(static_cast<std::int64_t>(r.first_step())));
    o.emplace_back("last_step", Value(static_cast<std::int64_t>(r.last_step())));
    if (r.world() != nullptr) o.emplace_back("hash", Value(ecs::hash_text(ecs::world_hash(*r.world()))));
    o.emplace_back("checked_steps", Value(static_cast<std::int64_t>(r.checked_steps())));
    o.emplace_back("applied_inputs", Value(static_cast<std::int64_t>(r.applied_inputs())));
    o.emplace_back("dropped_host_records", Value(static_cast<std::int64_t>(r.dropped_host_records())));
    o.emplace_back("diverged", Value(r.diverged()));
    if (r.diverged()) {
        o.emplace_back("diverged_step", Value(static_cast<std::int64_t>(r.divergence().step)));
        o.emplace_back("recorded_hash", Value(ecs::hash_text(r.divergence().recorded)));
        o.emplace_back("replayed_hash", Value(ecs::hash_text(r.divergence().replayed)));
    }
    o.emplace_back("differences", differences_json(r));
    o.emplace_back("manifest", manifest_json_value(r.manifest()));
    return Value(std::move(o));
}

bool datasets_arg(const Session& s, const CommandArgs& a, std::vector<sim::DatasetRef>& out, std::string& error);

bool record_options(const Session& s, const CommandArgs& a, sim::RecordOptions& o, std::string& error) {
    std::uint64_t hash = 1;
    if (!a.whole("keyframe_every", 10'000, 0, kMaxWholeArg, o.keyframe_every, error) || !a.whole("hash_every", 1, 1, 0xFFFFFFFFu, hash, error)) return false;
    o.hash_every = static_cast<std::uint32_t>(hash);
    return datasets_arg(s, a, o.datasets, error);
}

// datasets as [{"id", "version", "licence", "file"}]: the engine hashes each file (sim::dataset_from_file)
bool datasets_arg(const Session& s, const CommandArgs& a, std::vector<sim::DatasetRef>& out, std::string& error) {
    const Value* d = a.get("datasets");
    if (d == nullptr) return true;
    if (d->type() != core::json::Type::Array) { error = "datasets: an array of {id, version, licence, file}"; return false; }
    for (const Value& e : d->as_array()) {
        const Value* id = e.type() == core::json::Type::Object ? e.find("id") : nullptr;
        const Value* version = e.type() == core::json::Type::Object ? e.find("version") : nullptr;
        const Value* licence = e.type() == core::json::Type::Object ? e.find("licence") : nullptr;
        const Value* file = e.type() == core::json::Type::Object ? e.find("file") : nullptr;
        for (const Value* v : {id, version, licence, file})
            if (v == nullptr || v->type() != core::json::Type::String) { error = "datasets: every dataset names id, version, licence and file as texts"; return false; }
        sim::DatasetRef ref;
        std::string path;
        if (!caller_path(s, "datasets[" + std::to_string(out.size()) + "].file", file->as_string(), Reach::Read, path, error)) return false;
        if (!sim::dataset_from_file(id->as_string(), version->as_string(), licence->as_string(), path, ref, error)) return false;
        out.push_back(std::move(ref));
    }
    return true;
}

std::string busy_message() {
    return "the job pool is busy (" + std::to_string(jobs::outstanding()) + " jobs queued or running): retry when it is idle";
}

CommandResult recording_begun(Session& s) {
    return CommandResult::success(Value(Object{{"recording", Value(true)}, {"first_step", Value(static_cast<std::int64_t>(s.recorder()->first_step()))}}));
}

CommandResult playback_begun(Session& s) {
    Value v = replay_json(*s.replay());
    v.set("into", Value("play"));
    return CommandResult::success(std::move(v));
}

// The answer for a caller that waits, once what the play's code holds up has begun or its play ended.
CommandResult begins_later(bool (Session::*waits)() const noexcept, bool (*begun)(Session&), CommandResult (*answer)(Session&)) {
    CommandResult r = CommandResult::success(Value(Object{{"starting", Value(true)}}));
    r.later = [waits, begun, answer](Session& s, CommandResult& out) {
        if ((s.*waits)()) return false;
        if (begun(s)) out = answer(s);
        else if (s.playing()) out = CommandResult::fail("it did not begin: the console says why");
        else out = CommandResult::fail(s.play_refusal().empty() ? "the play ended before it began" : s.play_refusal());
        return true;
    };
    return r;
}

CommandResult run_record_cmd(Session& s, const CommandArgs& a) {
    std::string error;
    sim::RecordOptions o;
    if (!record_options(s, a, o, error)) return CommandResult::fail(error);
    const std::string scenario = a.str("scenario");
    if (scenario.empty()) {
        if (!s.start_recording(o, error)) return CommandResult::fail(error);
        if (!s.recording_waits()) return recording_begun(s);
        return begins_later(&Session::recording_waits, [](Session& now) { return now.recorder() != nullptr; }, &recording_begun);
    }
    const std::string given = a.str("out");
    if (given.empty()) return CommandResult::fail("out: the recording directory to write");
    std::string dir;
    if (!caller_path(s, "out", given, Reach::Write, dir, error)) return CommandResult::fail(error);
    sim::ScenarioRecording q;
    q.scenario = scenario;
    std::uint64_t hz = 0;
    if (!a.whole("seed", 1, 0, kMaxWholeArg, q.seed, error) || !a.whole("entities", 1000, 0, 100'000'000, q.entities, error) ||
        !a.whole("steps", 1000, 0, kMaxWholeArg, q.steps, error) || !a.whole("hz", 0, 0, sim::kMaxBaseHz, hz, error))
        return CommandResult::fail(error);
    q.hz = static_cast<std::uint32_t>(hz);
    if (a.get("epoch") != nullptr && !sim::parse_utc(a.str("epoch"), q.epoch_ns)) return CommandResult::fail("epoch: a UTC time like 2026-10-19T12:00:00Z");
    if (!ecs::parse_phase_execution(a.str("execution", "auto"), q.execution)) return CommandResult::fail("execution: auto, inline or parallel");
    if (const Value* params = a.get("params")) {
        if (params->type() != core::json::Type::Object) return CommandResult::fail("params: the scenario's parameter set, an object");
        q.params = *params;
    }
    q.options = o;
    if (const Value* in = a.get("inputs")) {
        if (in->type() != core::json::Type::Array) return CommandResult::fail("inputs: an array of inputs, each with the step that applies it");
        for (const Value& i : in->as_array()) {
            const Value* step = i.type() == core::json::Type::Object ? i.find("step") : nullptr;
            if (step == nullptr || step->type() != core::json::Type::Int || step->as_int() < 1) return CommandResult::fail("inputs: every input names its step (at least 1)");
            q.inputs.emplace_back(static_cast<std::uint64_t>(step->as_int()), i);
        }
    }
    if (jobs::outstanding() != 0) return CommandResult::fail(busy_message());
    sim::Recording r;
    if (!sim::record_scenario(q, r, error) || !sim::write_recording(dir, r, error)) return CommandResult::fail(error);
    Value v = manifest_json_value(r.manifest);
    v.set("out", Value(dir));
    return CommandResult::success(std::move(v));
}

// run.finish: ends the play-mode recording and writes it
CommandResult run_finish_cmd(Session& s, const CommandArgs& a) {
    const std::string given = a.str("out");
    if (given.empty()) return CommandResult::fail("out: the recording directory to write");
    std::string dir, error;
    if (!caller_path(s, "out", given, Reach::Write, dir, error)) return CommandResult::fail(error);
    sim::Recording r;
    if (!s.finish_recording(r, error) || !sim::write_recording(dir, r, error)) return CommandResult::fail(error);
    Value v = manifest_json_value(r.manifest);
    v.set("out", Value(dir));
    return CommandResult::success(std::move(v));
}

// `host` keeps the datasets named by the arguments alive for the replay's comparison
std::unique_ptr<sim::Replay> open_replay(const Session& s, const CommandArgs& a, std::vector<sim::DatasetRef>& host, std::string& error) {
    const std::string given = a.str("dir");
    if (given.empty()) { error = "dir: the recording directory"; return nullptr; }
    std::string dir;
    if (!caller_path(s, "dir", given, Reach::Read, dir, error)) return nullptr;
    if (!datasets_arg(s, a, host, error)) return nullptr;
    sim::Recording r;
    if (!sim::read_recording(dir, r, error)) return nullptr;
    sim::ReplayOptions o;
    o.strict = a.flag("strict");
    o.stop_on_divergence = !a.flag("continue");
    if (a.get("datasets") != nullptr) o.host_datasets = &host;
    return sim::Replay::open(std::move(r), o, error);
}

CommandResult run_replay_cmd(Session& s, const CommandArgs& a) {
    if (a.flag("play") && !s.play_waits()) {  // it plays the scene that opens, as a pressed Play does
        if (std::optional<CommandResult> waits = s.after_read("run.replay", a.params); waits.has_value()) return std::move(*waits);
    }
    std::string error;
    std::vector<sim::DatasetRef> host;
    std::unique_ptr<sim::Replay> r = open_replay(s, a, host, error);
    if (r == nullptr) return CommandResult::fail(error);
    if (a.flag("play")) {
        if (r->manifest().scenario.empty() && s.active() != nullptr) {
            if (CommandResult started = start_play(s, {}, std::nullopt, std::move(r)); !started.ok) return started;
            if (s.replay_waits()) return begins_later(&Session::replay_waits, [](Session& now) { return now.replay() != nullptr; }, &playback_begun);
        } else if (!s.play_replay(std::move(r), error)) {
            return CommandResult::fail(error);
        }
        return playback_begun(s);
    }
    if (jobs::outstanding() != 0) return CommandResult::fail(busy_message());
    if (!r->build(error)) return CommandResult::fail(error);
    std::uint64_t seek = 0, to_step = 0;
    if (!a.whole("seek", 0, 0, kMaxWholeArg, seek, error) || !a.whole("to", r->last_step(), 0, kMaxWholeArg, to_step, error)) return CommandResult::fail(error);
    if (a.get("seek") != nullptr && !r->seek(seek, error)) return CommandResult::fail(error);
    if (a.get("seek") == nullptr || a.get("to") != nullptr) {
        const auto to = std::min<std::uint64_t>(to_step, r->last_step());
        if (to > r->simulation()->step()) {
            r->simulation()->stop_at(0);
            (void)r->simulation()->run_until(to);
            r->simulation()->stop_at(r->last_step());
        }
    }
    return CommandResult::success(replay_json(*r));
}

// run.seek: the playback in play mode to a step, through the nearest keyframe
CommandResult run_seek_cmd(Session& s, const CommandArgs& a) {
    sim::Replay* r = s.replay();
    if (s.replay_waits()) return CommandResult::fail("the playback has not begun. " + s.play_note());
    if (r == nullptr) return CommandResult::fail("no playback: run.replay with play true first");
    if (a.get("step") == nullptr) return CommandResult::fail("step: the step to seek to");
    std::string error;
    std::uint64_t step = 0;
    if (!a.whole("step", 0, 0, kMaxWholeArg, step, error)) return CommandResult::fail(error);
    if (!r->seek(step, error)) {
        s.touch("play");
        return CommandResult::fail(error);
    }
    s.touch("play");
    return CommandResult::success(replay_json(*r));
}

// run.verify: the whole recording replayed with every hash, keyframe and the final hash checked
CommandResult run_verify_cmd(Session& s, const CommandArgs& a) {
    std::string error;
    std::vector<sim::DatasetRef> host;
    std::unique_ptr<sim::Replay> r = open_replay(s, a, host, error);
    if (r == nullptr) return CommandResult::fail(error);
    if (jobs::outstanding() != 0) return CommandResult::fail(busy_message());
    if (!r->build(error)) return CommandResult::fail(error);
    (void)r->run_to_end();
    const bool complete = r->simulation()->step() == r->last_step();
    const bool verified = !r->diverged() && complete && ecs::world_hash(*r->world()) == r->manifest().final_hash;
    Value v = replay_json(*r);
    v.set("verified", Value(verified));
    return CommandResult::success(std::move(v));
}

CommandResult run_input_cmd(Session& s, const CommandArgs& a) {
    if (s.replay() != nullptr || s.replay_waits()) return CommandResult::fail("a playback applies the recorded inputs only");
    if (s.world() == nullptr) return CommandResult::fail("not playing: start play mode first");
    std::string error;
    if (!sim::record_input(*s.world(), a.params, error)) return CommandResult::fail(error);
    s.touch("play");
    Object o;
    o.emplace_back("pending", Value(static_cast<std::int64_t>(s.world()->pending_command_count())));
    o.emplace_back("applies_at_step", Value(static_cast<std::int64_t>(s.simulation()->step() + 1)));
    return CommandResult::success(Value(std::move(o)));
}

// run.status: the recording or the playback of play mode
CommandResult run_status_cmd(Session& s, const CommandArgs&) {
    if (sim::Replay* r = s.replay()) {
        Value v = replay_json(*r);
        v.set("mode", Value("playback"));
        return CommandResult::success(std::move(v));
    }
    Object o;
    if (s.replay_waits() || s.recording_waits()) return CommandResult::success(Value(Object{{"mode", Value(s.replay_waits() ? "playback" : "recording")}, {"starting", Value(true)}}));
    if (sim::Recorder* rec = s.recorder()) {
        o.emplace_back("mode", Value("recording"));
        o.emplace_back("first_step", Value(static_cast<std::int64_t>(rec->first_step())));
        o.emplace_back("steps", Value(static_cast<std::int64_t>(rec->stats().steps)));
        o.emplace_back("input_steps", Value(static_cast<std::int64_t>(rec->stats().input_steps)));
        o.emplace_back("input_bytes", Value(static_cast<std::int64_t>(rec->stats().input_bytes)));
        o.emplace_back("keyframes", Value(static_cast<std::int64_t>(rec->stats().keyframes)));
        return CommandResult::success(Value(std::move(o)));
    }
    o.emplace_back("mode", Value("none"));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kRunRecord[] = {
    {"scenario", "string", "record this scenario headless into out; without it, start recording the play-mode clock (run.finish writes it)", false},
    {"out", "string", "the recording directory (with scenario)", false},
    {"steps", "number", "scenario steps (default 1000)", false},
    {"seed", "number", "scenario seed (default 1)", false},
    {"entities", "number", "scenario entities (default 1000)", false},
    {"hz", "number", "base rate (default: the scenario's)", false},
    {"epoch", "string", "simulated UTC of step 0 (default 1970-01-01T00:00:00Z)", false},
    {"params", "object", "the scenario's parameter set (jage sim scenarios lists them)", false},
    {"execution", "string", "phase execution: auto (default), inline or parallel; the recording is the same", false},
    {"inputs", "array", "external inputs, each a run.input object with the step that applies it", false},
    {"keyframe_every", "number", "steps between keyframes (default 10000; 0: start and end only)", false},
    {"hash_every", "number", "the world hash of every n-th step goes into the log (default 1)", false},
    {"datasets", "array", "datasets the run read, each {id, version, licence, file}: the engine hashes the file", false}};
constexpr CommandParam kRunFinish[] = {{"out", "string", "the recording directory to write", true}};
constexpr CommandParam kRunReplay[] = {
    {"dir", "string", "the recording directory", true},
    {"play", "bool", "load it into play mode for viewing (paused at its first step) instead of replaying headless", false},
    {"seek", "number", "headless: seek to this step first", false},
    {"to", "number", "headless: replay to this step (default the end)", false},
    {"strict", "bool", "refuse a recording whose engine, modules, build or datasets differ", false},
    {"continue", "bool", "run on past the first diverging step (it stays reported)", false},
    {"datasets", "array", "the datasets to compare with the recorded host datasets, each {id, version, licence, file}", false}};
constexpr CommandParam kRunSeek[] = {{"step", "number", "the step, through the nearest keyframe", true}};
constexpr CommandParam kRunVerify[] = {{"dir", "string", "the recording directory", true}, {"strict", "bool", "refuse version differences", false},
                                       {"continue", "bool", "run on past the first diverging step (it stays reported)", false},
                                       {"datasets", "array", "the datasets to compare with the recorded host datasets, each {id, version, licence, file}", false}};
constexpr CommandParam kRunInput[] = {
    {"op", "string", "set, create, destroy, enable, disable, add or remove", true},
    {"entity", "string", "the entity: its id or index:generation (not for create)", false},
    {"component", "string", "the component name (set, add, remove)", false},
    {"value", "object", "set: the component value in its document form", false},
    {"components", "object", "create: component names and values", false}};
constexpr CommandParam kRunStatus[] = {{"", "", "", false}};
}  // namespace

void link_run_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("run.record", "Record Run", "Play", "", "records a scenario run with its external inputs into a recording (manifest, input log, keyframes), or starts recording the play-mode clock", kRunRecord, &run_record_cmd, false, false, false, Runs);
JAGE_EDITOR_COMMAND("run.finish", "Finish Run Recording", "Play", "", "ends the play-mode recording and writes it into a recording directory", kRunFinish, &run_finish_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("run.replay", "Replay Run", "Play", "", "replays a recording headless (version differences first, then the first diverging step, if any) or loads it into play mode for viewing", kRunReplay, &run_replay_cmd, false, false, false, Runs);
JAGE_EDITOR_COMMAND("run.seek", "Seek Run", "Play", "", "moves the playback in play mode to a step through the nearest keyframe, checking the hashes on the way", kRunSeek, &run_seek_cmd, false, false, false, Runs);
JAGE_EDITOR_COMMAND("run.verify", "Verify Run", "Play", "", "replays a whole recording and checks every hash, keyframe and the final hash", kRunVerify, &run_verify_cmd, false, false, false, Runs);
JAGE_EDITOR_COMMAND("run.input", "Run Input", "Play", "", "records an external input (set, create, destroy, enable, disable, add, remove) into the play-mode world; it applies at the next step", kRunInput, &run_input_cmd, false, false, false, None);
JAGE_EDITOR_COMMAND("run.status", "Run Status", "Play", "", "the recording or playback of play mode: steps, inputs, keyframes, divergence, version differences", kRunStatus, &run_status_cmd, false, false, false, None);
