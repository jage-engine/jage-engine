// The speech device report (manual 26, "The speech report"): what a device's system voices do, as lines for the player's log.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/platform/speech.hpp"

namespace jage::platform::speech {
namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// "12.3 ms", or "none" for what did not happen
std::string ms(double v) {
    if (v < 0) return "none";
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f ms", v);
    return buf;
}

struct Run {
    void (*between)(void*) = nullptr;
    void* context = nullptr;
    Report* report = nullptr;
    void line(const std::string& text) const { report->lines.push_back("tts: " + text); }
    void miss(const std::string& text) const {
        report->failed = true;
        report->lines.push_back("tts: FAILED " + text);
    }
    void tick(double seconds) const {
        if (between != nullptr) between(context);
        (void)wait(between != nullptr ? std::min(seconds, 0.01) : seconds);
    }
};

// What one utterance did, each time in milliseconds since its speak(); -1 for what did not happen.
struct Spoken {
    double started = -1, first_word = -1, paused = -1, resumed = -1, ended = -1;
    int words = 0;
    EventType end = EventType::Started;  // Finished, Stopped or Failed once it ended
    Failure failure = Failure::None;
    std::string reason;
};

// Speaks `u` to its end: pauses at word `pause_at` for `hold` seconds, stops at Started when `stop_at_start`.
Spoken say(const Run& run, const Utterance& u, int pause_at, double hold, bool stop_at_start) {
    Spoken s;
    const Clock::time_point t0 = Clock::now();
    const Clock::time_point deadline = t0 + std::chrono::seconds(30);
    UtteranceId id = 0;
    if (const Status st = speak(u, &id); st != Status::Ok) {
        s.end = EventType::Failed;
        s.reason = "speak() answered " + std::string(status_name(st));
        return s;
    }
    bool holding = false, done = false;
    Clock::time_point resume_at{};
    std::vector<Event> events;
    while (!done && Clock::now() < deadline) {
        run.tick(holding ? std::max(0.001, std::chrono::duration<double>(resume_at - Clock::now()).count()) : 0.05);
        if (holding && Clock::now() >= resume_at) {
            holding = false;
            (void)resume();
        }
        events.clear();
        (void)poll(events);
        for (const Event& e : events) {
            if (e.id != id) continue;
            const double t = ms_since(t0);
            switch (e.type) {
            case EventType::Started:
                s.started = t;
                if (stop_at_start) (void)stop();
                break;
            case EventType::Word:
                if (++s.words == 1) s.first_word = t;
                if (s.words == pause_at && pause() == Status::Ok) {
                    holding = true;
                    resume_at = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(hold));
                }
                break;
            case EventType::Paused: s.paused = t; break;
            case EventType::Resumed: s.resumed = t; break;
            case EventType::Finished: case EventType::Stopped: case EventType::Failed:
                s.end = e.type;
                s.ended = t;
                s.failure = e.failure;
                s.reason = e.reason;
                done = true;
                break;
            }
        }
    }
    if (!done) {
        (void)stop();
        events.clear();
        (void)poll(events);
        s.reason = "no end within 30 s";
    }
    return s;
}

// Waits up to 15 s while a warm-up runs; false when it did not end.
bool settle(const Run& run) {
    const Clock::time_point t0 = Clock::now();
    while (flags().warming && ms_since(t0) < 15000.0) run.tick(0.05);
    return !flags().warming;
}

std::string ending(const Spoken& s) {
    if (s.end == EventType::Started) return s.reason;
    std::string out = std::string(event_name(s.end)) + " " + ms(s.ended);
    if (s.end == EventType::Failed) out += " " + std::string(failure_name(s.failure)) + ": " + s.reason;
    return out;
}

}  // namespace

Report device_report(void (*between)(void*), void* context) {
    Report report;
    const Run run{between, context, &report};
    const Clock::time_point t0 = Clock::now();
    prepare();
    State state = flags().state;
    while (state == State::Starting && ms_since(t0) < 15000.0) {
        run.tick(0.05);
        state = wait_ready(between != nullptr ? 0.0 : 0.05);
    }
    const Availability a = availability();
    run.line("backend " + std::string(a.backend) + " state " + std::string(state_name(state)) + " word-events " + (a.word_events ? "yes" : "no") + " pause " +
             (a.pause == PauseKind::AtWord ? "at-word" : "in-place") + " after " + ms(ms_since(t0)));
    if (state != State::Ready) {
        run.miss("the speech service is not ready: " + a.reason);
        shutdown();
        return report;
    }
    std::vector<Voice> list;
    (void)voices(list);
    const std::string language = has_voice("de-DE") == 1 ? "de-DE" : has_voice("en-US") == 1 ? "en-US" : "";
    int matching = 0;
    for (const Voice& v : list) {
        if (language.empty() || match_voice({v}, language) < 0) continue;
        ++matching;
        run.line("voice " + v.id + " " + v.language + " " + std::string(quality_name(v.quality)) + (v.network ? " network" : " local"));
    }
    run.line(std::to_string(list.size()) + " voices, " + std::to_string(matching) + " for " + (language.empty() ? std::string("the default voice") : language));
    if (list.empty()) run.miss("no installed voice");
    // the default voice's warm-up of the first prepare(), then the report's own voice warmed before the first utterance
    const bool first_warmed = settle(run);
    const Clock::time_point warm_start = Clock::now();
    prepare(language);
    const bool warmed = first_warmed && settle(run);
    const std::string warm = "warm-up of " + (language.empty() ? std::string("the default voice") : language) + " ended after " + ms(ms_since(warm_start));
    if (warmed) run.line(warm);
    else run.miss("a warm-up did not end within 15 s");
    Utterance u;
    u.language = language;
    u.text = language.starts_with("de") ? "Guten Morgen, wie geht es dir?" : "Good morning, how are you?";
    double spoken_ms[3] = {-1, -1, -1};  // Started to Finished at rate 1, 0.5 and 2
    int slot = 0;
    for (const char* rate : {"1", "0.5", "2"}) {
        u.rate = rate[0] == '1' ? 1.0f : rate[0] == '2' ? 2.0f : 0.5f;
        const Spoken s = say(run, u, 0, 0, false);
        const bool finished = s.end == EventType::Finished && s.started >= 0;
        if (finished) spoken_ms[slot] = s.ended - s.started;
        ++slot;
        const std::string text = std::string("rate ") + rate + ": started " + ms(s.started) + ", " + std::to_string(s.words) + " words, first word " + ms(s.first_word) + ", " + ending(s) +
                                 ", spoken " + ms(finished ? s.ended - s.started : -1);
        if (finished && (s.words > 0 || !a.word_events)) run.line(text);
        else run.miss(text + (finished ? ": no Word event from a backend that gives them" : ""));
    }
    const std::string rates = "rate 0.5 speaks " + ms(spoken_ms[1]) + ", rate 2 " + ms(spoken_ms[2]);
    if (a.backend == "null") run.line("rates: the null backend speaks no audio, so its rates take the same time");
    else if (spoken_ms[1] > spoken_ms[2] && spoken_ms[2] > 0) run.line(rates);
    else run.miss(rates + ": rate 0.5 is not the slower one");
    u.rate = 1.0f;
    const Spoken p = say(run, u, 2, 0.5, false);
    const std::string paused = "pause at word 2 for 500 ms: paused " + ms(p.paused) + ", resumed " + ms(p.resumed) + ", " + std::to_string(p.words) + " words, " + ending(p);
    if (p.paused >= 0 && p.resumed > p.paused && p.end == EventType::Finished) run.line(paused);
    else run.miss(paused);
    const Spoken st = say(run, u, 0, 0, true);
    const std::string stopped = "stop at started: started " + ms(st.started) + ", " + ending(st);
    if (st.started >= 0 && st.end == EventType::Stopped) run.line(stopped);
    else run.miss(stopped);
    Utterance unknown = u;
    unknown.language = "xx-XX";
    const Spoken x = say(run, unknown, 0, 0, false);
    if (x.end == EventType::Failed && x.failure == Failure::UnknownLanguage) run.line("language xx-XX: " + ending(x));
    else run.miss("language xx-XX: " + ending(x));
    shutdown();
    std::vector<Event> rest;
    (void)poll(rest);
    return report;
}

}  // namespace jage::platform::speech
