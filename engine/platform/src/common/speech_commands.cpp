// `jage tts` and the speech test-scene probe (manual 04, "Text to speech").
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/speech.hpp"

namespace jage::platform::speech {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Options {
    std::string sub, text, language, voice;
    float rate = 1.0f, pitch = 1.0f, volume = 1.0f;
    int pause_at = 0;
    double pause_for = 1.0, timeout = 15.0;
    bool json = false, null = false, warm = false;
};

bool number(std::string_view text, double& out) {
    const std::string s(text);
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return !s.empty() && end == s.c_str() + s.size();
}

bool parse(std::span<const std::string_view> args, Options& o, std::string& error) {
    bool positional_only = false;  // after "--" every argument is the text
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (!positional_only && a == "--") {
            positional_only = true;
            continue;
        }
        if (positional_only) {
            if (o.sub != "say" || !o.text.empty()) { error = "unexpected argument " + std::string(a); return false; }
            o.text = a;
            continue;
        }
        auto value = [&](std::string_view& out) {
            if (i + 1 >= args.size()) { error = std::string(a) + " needs a value"; return false; }
            out = args[++i];
            return true;
        };
        std::string_view v;
        double d = 0;
        if (a == "--json") o.json = true;
        else if (a == "--warm") o.warm = true;
        else if (a == "--backend") {
            if (!value(v)) return false;
            if (v == "null") o.null = true;
            else if (v != "system") { error = "--backend takes system or null"; return false; }
        } else if (a == "--language") { if (!value(v)) return false; o.language = v; }
        else if (a == "--voice") { if (!value(v)) return false; o.voice = v; }
        else if (a == "--rate" || a == "--pitch" || a == "--volume" || a == "--pause-for" || a == "--timeout" || a == "--pause-at") {
            if (!value(v)) return false;
            if (!number(v, d)) { error = std::string(a) + " takes a number"; return false; }
            if (a == "--rate") o.rate = static_cast<float>(d);
            else if (a == "--pitch") o.pitch = static_cast<float>(d);
            else if (a == "--volume") o.volume = static_cast<float>(d);
            else if (a == "--pause-for") o.pause_for = d;
            else if (a == "--timeout") o.timeout = d;
            else o.pause_at = static_cast<int>(d);
        } else if (!a.empty() && a[0] == '-') { error = "unknown option " + std::string(a); return false; }
        else if (o.sub.empty() && (a == "say" || a == "voices")) o.sub = a;
        else if (o.sub == "say" && o.text.empty()) o.text = a;
        else { error = "unexpected argument " + std::string(a); return false; }
    }
    if (o.sub == "say" && o.text.empty()) { error = "tts say needs a text (one that starts with '-' after --)"; return false; }
    if (!(o.timeout > 0)) { error = "--timeout takes seconds above 0"; return false; }
    if (!(o.pause_for >= 0)) { error = "--pause-for takes seconds, 0 or more"; return false; }
    return true;
}

Value availability_json(const Availability& a) {
    return Value(Object{{"state", Value(state_name(a.state))}, {"backend", Value(a.backend)}, {"reason", Value(a.reason)},
                        {"word_events", Value(a.word_events)}, {"pause", Value(a.pause == PauseKind::AtWord ? "at-word" : "in-place")}});
}

// Exit codes: 0 ok, 1 refused (unavailable, refused by the system, failed or stopped), 2 usage (manual 02), 3 timeout (declared by tts say).
constexpr int kOk = 0, kRefused = 1, kUsage = 2, kTimeout = 3;

struct Outcome {
    int code = kOk;
    Value result;  // the one document --json prints
    std::vector<std::string> lines;  // the text form
};

Outcome error_outcome(int code, std::string_view status, const std::string& message) {
    Outcome out;
    out.code = code;
    out.result = Value(Object{{"error", Value(Object{{"code", Value(code)}, {"status", Value(status)}, {"message", Value(message)}})}});
    out.lines.push_back(std::string(status) + ": " + message);
    return out;
}

Outcome run_status(const Options& o) {
    const State s = wait_ready(o.timeout);
    const Availability a = availability();
    Outcome out;
    out.code = s == State::Ready ? kOk : kRefused;
    out.result = availability_json(a);
    out.lines.push_back("state " + std::string(state_name(a.state)) + " backend " + std::string(a.backend) + " word-events " + (a.word_events ? "yes" : "no") + " pause " +
                        (a.pause == PauseKind::AtWord ? "at-word" : "in-place"));
    if (!a.reason.empty()) out.lines.push_back("reason " + a.reason);
    return out;
}

Outcome run_voices(const Options& o) {
    const State s = wait_ready(o.timeout);
    std::vector<Voice> list;
    const Status st = voices(list);
    if (s != State::Ready || st != Status::Ok) {
        const Availability a = availability();
        return error_outcome(kRefused, status_name(st == Status::Ok ? Status::NotReady : st), a.reason.empty() ? std::string("the speech service is not ready") : a.reason);
    }
    Outcome out;
    Array rows;
    char buf[256];
    for (const Voice& v : list) {
        if (!o.language.empty() && match_voice({v}, o.language) < 0) continue;
        rows.emplace_back(Object{{"id", Value(v.id)}, {"name", Value(v.name)}, {"language", Value(v.language)}, {"quality", Value(quality_name(v.quality))}, {"network", Value(v.network)}});
        std::snprintf(buf, sizeof buf, "%-48s %-8s %-9s %-7s %s", v.id.c_str(), v.language.c_str(), std::string(quality_name(v.quality)).c_str(), v.network ? "network" : "local", v.name.c_str());
        out.lines.emplace_back(buf);
    }
    out.result = Value(Object{{"voices", Value(std::move(rows))}});
    return out;
}

Outcome run_say(const Options& o) {
    using Clock = std::chrono::steady_clock;
    const Clock::time_point t0 = Clock::now();
    Utterance u;
    u.text = o.text;
    u.language = o.language;
    u.voice = o.voice;
    u.rate = o.rate;
    u.pitch = o.pitch;
    u.volume = o.volume;
    if (o.warm) {
        prepare(o.language, o.voice);
        (void)wait_ready(o.timeout);
    }
    const Clock::time_point spoken = Clock::now();
    const Status st = speak(u);
    if (st == Status::InvalidText || st == Status::InvalidParameter)
        return error_outcome(kUsage, status_name(st), st == Status::InvalidText ? "the text is empty, longer than 4000 bytes or not UTF-8" : "rate and pitch take 0.5 to 2, volume 0 to 1, and a voice speaks the language given with it");
    if (st != Status::Ok) {
        const Availability a = availability();
        return error_outcome(kRefused, status_name(st), a.reason);
    }
    Outcome out;
    out.code = kTimeout;
    Array events;
    int words = 0;
    bool done = false, paused_now = false;
    Clock::time_point resume_at{};
    const Clock::time_point deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(o.timeout));
    std::vector<Event> taken;
    taken.reserve(64);
    char buf[64];
    while (!done && Clock::now() < deadline) {
        double slice = std::chrono::duration<double>(deadline - Clock::now()).count();
        if (paused_now) slice = std::min(slice, std::max(0.0, std::chrono::duration<double>(resume_at - Clock::now()).count()));
        (void)wait(std::max(0.001, slice));
        if (paused_now && Clock::now() >= resume_at) {
            paused_now = false;
            (void)resume();
        }
        taken.clear();
        (void)poll(taken);
        for (const Event& e : taken) {
            const double t = std::chrono::duration<double, std::milli>(Clock::now() - spoken).count();
            Object entry{{"ms", Value(t)}, {"event", Value(event_name(e.type))}, {"id", Value(static_cast<std::uint64_t>(e.id))}};
            std::snprintf(buf, sizeof buf, "%9.1f ms %-8s %llu", t, std::string(event_name(e.type)).c_str(), static_cast<unsigned long long>(e.id));
            std::string text = buf;
            if (e.type == EventType::Word) {
                const std::string word = o.text.substr(e.offset, e.length);
                entry.emplace_back("offset", Value(static_cast<std::int64_t>(e.offset)));
                entry.emplace_back("length", Value(static_cast<std::int64_t>(e.length)));
                entry.emplace_back("offset16", Value(static_cast<std::int64_t>(e.offset16)));
                entry.emplace_back("length16", Value(static_cast<std::int64_t>(e.length16)));
                entry.emplace_back("word", Value(word));
                text += " " + std::to_string(e.offset) + "+" + std::to_string(e.length) + " \"" + word + "\"";
                if (++words == o.pause_at && pause() == Status::Ok) {
                    paused_now = true;
                    resume_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(o.pause_for));
                }
            }
            if (e.type == EventType::Failed) {
                entry.emplace_back("failure", Value(failure_name(e.failure)));
                entry.emplace_back("reason", Value(e.reason));
                text += " " + std::string(failure_name(e.failure)) + ": " + e.reason;
            }
            events.emplace_back(std::move(entry));
            out.lines.push_back(std::move(text));
            if (e.type == EventType::Finished) { done = true; out.code = kOk; }
            if (e.type == EventType::Stopped || e.type == EventType::Failed) { done = true; out.code = kRefused; }
        }
    }
    if (!done) {
        (void)stop();
        taken.clear();
        (void)poll(taken);
        std::snprintf(buf, sizeof buf, "timeout after %.1f s", o.timeout);
        out.lines.emplace_back(buf);
    }
    const Availability a = availability();
    out.result = Value(Object{{"backend", Value(a.backend)}, {"outcome", Value(out.code == kOk ? "finished" : out.code == kRefused ? "ended" : "timeout")},
                              {"warmed", Value(o.warm)}, {"warm_ms", Value(std::chrono::duration<double, std::milli>(spoken - t0).count())},
                              {"events", Value(std::move(events))}});
    return out;
}

void print(const Outcome& out, bool json) {
    if (json) {
        std::string text = core::json::write(out.result);
        if (text.empty() || text.back() != '\n') text.push_back('\n');
        std::fputs(text.c_str(), stdout);
        return;
    }
    for (const std::string& line : out.lines) std::printf("%s\n", line.c_str());
}

// `jage tts [say <text> ... | voices ...]`: the system's speech from the command line and from MCP.
int cmd_tts(std::span<const std::string_view> args) {
    Options o;
    std::string error;
    if (!parse(args, o, error)) {
        if (std::find(args.begin(), args.end(), std::string_view("--json")) != args.end()) print(error_outcome(kUsage, "usage", "tts: " + error), true);
        else core::emit(core::Severity::Error, "platform", "tts: " + error);
        return kUsage;
    }
    // the process's speech belongs to one consumer: a game's open utterances are not taken over
    if (speaking()) {
        print(error_outcome(kRefused, "busy", "another consumer in this process has utterances open"), o.json);
        return kRefused;
    }
    const Backend before = selected();
    select(o.null ? Backend::Null : Backend::System);
    const Outcome out = o.sub == "say" ? run_say(o) : o.sub == "voices" ? run_voices(o) : run_status(o);
    print(out, o.json);
    shutdown();
    std::vector<Event> rest;
    (void)poll(rest);
    select(before);
    return out.code;
}

bool check(bool ok, const char* what) {
    if (!ok) core::emit(core::Severity::Error, "platform", what);
    return ok;
}

// The contract on the null backend, headless on every profile: event order, words, stop, a refused request.
bool probe_speech_null() {
    const Backend before = selected();
    select(Backend::Null);
    null_backend::configure({});
    bool ok = true;
    std::vector<Event> events;
    events.reserve(16);
    Utterance u;
    u.text = "eins zwei";
    UtteranceId id = 0;
    ok &= check(speak(u, &id) == Status::Ok && id != 0, "the null backend takes an utterance");
    (void)poll(events);
    ok &= check(events.size() == 4 && events[0].type == EventType::Started && events[1].type == EventType::Word && events[1].offset == 0 && events[1].length == 4 &&
                    events[2].offset == 5 && events[3].type == EventType::Finished && !speaking(),
                "Started, a Word per word, Finished");
    u.text.clear();
    ok &= check(speak(u) == Status::InvalidText, "an empty text is refused");
    shutdown();
    select(before);
    return ok;
}

}  // namespace
}  // namespace jage::platform::speech

JAGE_COMMAND("tts", "platform", "speak a text with the system's own voices, list the installed voices, or print the speech service's state",
             "[say [--] <text> [--language <tag>] [--voice <id>] [--rate <0.5-2>] [--pitch <0.5-2>] [--volume <0-1>] [--pause-at <word> --pause-for <s>] [--warm] | voices [--language <tag>]] [--backend system|null] [--timeout <s>] [--json]",
             &jage::platform::speech::cmd_tts, None,
             {.values = "language voice rate pitch volume pause-at pause-for backend timeout", .flags = "warm json"});
JAGE_TEST_SCENE_PROBE("speech-null", "platform", &jage::platform::speech::probe_speech_null);
