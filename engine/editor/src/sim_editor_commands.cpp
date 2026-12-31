#include <charconv>
#include <cstdint>
#include <string>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/sim/sim.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value status_json(Session& s) {
    Object o;
    o.emplace_back("playing", Value(s.playing()));
    const sim::Simulation* sim = s.simulation();
    const std::uint32_t hz = sim != nullptr ? sim->clock().base_hz : s.sim_base_hz;
    const std::int64_t now = sim != nullptr ? sim->now_ns() : s.sim_epoch_ns;
    o.emplace_back("base_hz", Value(static_cast<std::int64_t>(hz)));
    o.emplace_back("epoch", Value(sim::format_utc(sim != nullptr ? sim->clock().epoch_ns : s.sim_epoch_ns)));
    o.emplace_back("step", Value(static_cast<std::int64_t>(sim != nullptr ? sim->step() : 0)));
    o.emplace_back("utc", Value(sim::format_utc(now)));
    o.emplace_back("utc_ns", Value(now));
    if (sim == nullptr) return Value(std::move(o));
    o.emplace_back("paused", Value(s.paused()));
    o.emplace_back("pace", Value(std::string(sim::pace_name(sim->pace()))));
    o.emplace_back("scale", Value(std::to_string(sim->scale_num()) + (sim->scale_den() == 1 ? std::string() : "/" + std::to_string(sim->scale_den()))));
    o.emplace_back("stop_at", Value(static_cast<std::int64_t>(sim->stop_step())));
    o.emplace_back("alpha", Value(sim->alpha()));
    o.emplace_back("frames", Value(static_cast<std::int64_t>(sim->stats().frames)));
    o.emplace_back("dropped_steps", Value(static_cast<std::int64_t>(sim->stats().dropped_steps)));
    Array systems;
    for (const sim::SystemInfo& i : sim->systems()) {
        Object e;
        e.emplace_back("name", Value(std::string(i.name)));
        e.emplace_back("subsystem", Value(std::string(i.subsystem)));
        e.emplace_back("group", Value(std::string(sim::group_name(i.group))));
        e.emplace_back("hz", Value(static_cast<std::int64_t>(i.hz == 0 ? hz : i.hz)));
        e.emplace_back("phase", Value(static_cast<std::int64_t>(i.phase)));
        e.emplace_back("order", Value(static_cast<std::int64_t>(i.order)));
        e.emplace_back("main_thread", Value(i.main));
        e.emplace_back("runs", Value(static_cast<std::int64_t>(i.runs)));
        if (i.simulation_lod) {
            e.emplace_back("lod_updated_rows", Value(i.selected_rows));
            e.emplace_back("lod_skipped_rows", Value(i.skipped_rows));
        }
        systems.emplace_back(Value(std::move(e)));
    }
    o.emplace_back("systems", Value(std::move(systems)));
    return Value(std::move(o));
}

// a step number or a UTC text from a parameter that may be a number or a string
bool point_arg(const CommandArgs& a, std::string_view key, const sim::Clock& c, std::uint64_t& step, std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) return false;
    if (v->is_number()) return a.whole(key, 0, 0, kMaxWholeArg, step, error);
    std::int64_t utc = 0;
    if (v->type() == core::json::Type::String && sim::parse_utc(v->as_string(), utc)) { step = c.step_at_or_after(utc); return true; }
    error = std::string(key) + ": a step number or a UTC time like 2026-10-19T12:00:00Z";
    return false;
}

CommandResult sim_status(Session& s, const CommandArgs&) { return CommandResult::success(status_json(s)); }

CommandResult sim_configure(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("the clock is configured before play mode starts: stop play mode first");
    if (a.get("hz") != nullptr) {
        std::uint64_t hz = 0;
        std::string error;
        if (!a.whole("hz", 0, 1, sim::kMaxBaseHz, hz, error)) return CommandResult::fail("hz: a whole base rate from 1 to 1000000");
        s.sim_base_hz = static_cast<std::uint32_t>(hz);
    }
    if (a.get("epoch") != nullptr) {
        std::int64_t epoch = 0;
        if (!sim::parse_utc(a.str("epoch"), epoch)) return CommandResult::fail("epoch: a UTC time like 2026-10-19T12:00:00Z");
        s.sim_epoch_ns = epoch;
    }
    return CommandResult::success(status_json(s));
}

CommandResult sim_step(Session& s, const CommandArgs& a) {
    sim::Simulation* sim = s.simulation();
    if (sim == nullptr) return CommandResult::fail("not playing");
    std::uint64_t count = 1;
    std::string error;
    if (!a.whole("count", 1, 1, kMaxWholeArg, count, error)) return CommandResult::fail(error);
    if (const std::string why = s.step_waits_for(); !why.empty()) return CommandResult::fail(why + "; no step runs before that");
    if (NetPlay* net = s.net_play()) {
        // multiplayer play: ticks of the shared clock, so every world and the network between them advance together
        net->paused = true;
        for (std::uint64_t i = 0; i < count; ++i) net->step();
        s.touch("play");
        return CommandResult::success(status_json(s));
    }
    s.pause(true);
    (void)sim->run(count);
    s.touch("play");
    return CommandResult::success(status_json(s));
}

CommandResult sim_run(Session& s, const CommandArgs& a) {
    sim::Simulation* sim = s.simulation();
    if (sim == nullptr) return CommandResult::fail("not playing");
    if (s.net_play() != nullptr) return CommandResult::fail("multiplayer play runs on its shared clock: sim.step ticks it, sim.pause stops it");
    std::uint64_t target = 0;
    std::string error;
    if (a.get("steps") != nullptr) {
        std::uint64_t steps = 0;
        if (!a.whole("steps", 1, 1, kMaxWholeArg, steps, error)) return CommandResult::fail(error);
        target = sim->step() + steps;
    } else if (!point_arg(a, "until", sim->clock(), target, error)) {
        return CommandResult::fail(error.empty() ? "steps or until (a step number or a UTC time)" : error);
    }
    if (a.flag("wait", true)) {
        if (const std::string why = s.step_waits_for(); !why.empty()) return CommandResult::fail(why + "; with wait false the clock runs there once that is over");
        (void)sim->run_until(target);  // headless and unbounded: returns when the clock is there
    } else {
        if (target <= sim->step()) {
            s.pause(true);             // a point the clock has reached (a UTC time at or before the epoch) stops now
        } else {
            sim->stop_at(target);      // the frames run there at the current pace and scale, then pause
            s.pause(false);
        }
    }
    s.touch("play");
    return CommandResult::success(status_json(s));
}

CommandResult sim_pause(Session& s, const CommandArgs& a) {
    sim::Simulation* sim = s.simulation();
    if (sim == nullptr) return CommandResult::fail("not playing");
    const bool paused = a.flag("paused", !s.paused());
    if (std::string why = resume_refusal(s, "sim.pause", paused); !why.empty()) return CommandResult::refusal(std::move(why));
    s.pause(paused);
    s.touch("play");
    return CommandResult::success(status_json(s));
}

// scale: a number (10, 0.25) or "a/b"; pace: realtime or unbounded
CommandResult sim_speed(Session& s, const CommandArgs& a) {
    sim::Simulation* sim = s.simulation();
    if (sim == nullptr) return CommandResult::fail("not playing");
    if (s.net_play() != nullptr) return CommandResult::fail("multiplayer play runs in real time on its shared clock; net.simulate changes the network");
    if (const Value* v = a.get("scale"); v != nullptr) {
        // as `jage sim scale`: 2.5, "2.5" and "5/2" agree; 2.5/1 and over six decimals are refused
        std::string text;
        if (v->is_number()) {
            char buf[64];
            const auto r = std::to_chars(buf, buf + sizeof buf, v->as_double());
            text.assign(buf, r.ptr);
        } else if (v->type() == core::json::Type::String) {
            text = v->as_string();
        }
        std::uint32_t num = 0, den = 0;
        if (!sim::parse_scale(text, num, den) || !sim->set_scale(num, den))
            return CommandResult::fail("scale: a number with at most six decimals or a/b with whole a and b, from 1/1000000 to 1000000 (got " + text + ")");
    }
    if (a.get("pace") != nullptr) {
        const std::string p = a.str("pace");
        if (p != "realtime" && p != "unbounded") return CommandResult::fail("pace: realtime or unbounded");
        sim->set_pace(p == "unbounded" ? sim::Pace::Unbounded : sim::Pace::RealTime);
    }
    s.touch("play");
    return CommandResult::success(status_json(s));
}

constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kConfigure[] = {
    {"hz", "number", "base rate in Hz (default 30); systems run at divisors of it", false},
    {"epoch", "string", "simulated UTC at step 0, e.g. 2026-10-19T12:00:00Z (default 1970-01-01T00:00:00Z)", false}};
constexpr CommandParam kStep[] = {{"count", "number", "base steps to run (default 1); pauses first", false}};
constexpr CommandParam kRun[] = {
    {"steps", "number", "base steps to run from now", false},
    {"until", "string", "a step number or a UTC time to run to (the first step ending at or after it)", false},
    {"wait", "bool", "true (default): run there now, unbounded; false: set a stop point and resume at the current pace", false}};
constexpr CommandParam kPause[] = {{"paused", "bool", "pause (true) or resume (false); toggles when absent", false}};
constexpr CommandParam kSpeed[] = {
    {"scale", "string", "real-time scale: 1 real time, 10 time lapse, 0.25 or 1/4 slow motion", false},
    {"pace", "string", "realtime (the frame time times the scale) or unbounded (as many steps as the frame budget allows)", false}};
}  // namespace

void link_sim_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("sim.status", "Simulation Clock", "Play", "", "the play-mode clock: step, simulated UTC, base rate, pace, scale, pause, stop point, systems with rates and runs", kNoParams, &sim_status, false, false, false, None);
JAGE_EDITOR_COMMAND("sim.configure", "Configure Clock", "Play", "", "sets the base rate and the UTC epoch play mode starts with, for this session; project.set base_rate_hz writes the project's own rate", kConfigure, &sim_configure, false, false, true, None);
JAGE_EDITOR_COMMAND("sim.step", "Step Simulation", "Play", "", "pauses and runs base steps of the play-mode clock (jage sim step)", kStep, &sim_step, true, false, true, Runs);
JAGE_EDITOR_COMMAND("sim.run", "Run Simulation Until", "Play", "", "runs the play-mode clock a number of steps or until a step or UTC time, now or at the current pace (jage sim run, until)", kRun, &sim_run, true, false, true, Runs);
JAGE_EDITOR_COMMAND("sim.pause", "Pause Simulation", "Play", "", "pauses or resumes the play-mode clock (jage sim pause, resume)", kPause, &sim_pause, true, false, true, None);
JAGE_EDITOR_COMMAND("sim.speed", "Simulation Speed", "Play", "", "sets the real-time scale and the pace of the play-mode clock (jage sim scale, pace)", kSpeed, &sim_speed, true, false, true, None);
