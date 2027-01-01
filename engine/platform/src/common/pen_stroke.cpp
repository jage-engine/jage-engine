// Recorded strokes of a pen (pen.hpp) and the command input-pen.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <utility>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {
struct Kind { EventType type; std::string_view name; };
constexpr Kind kKinds[] = {{EventType::PenHover, "hover"}, {EventType::TouchBegan, "down"}, {EventType::TouchMoved, "move"},
                           {EventType::TouchEnded, "up"}, {EventType::TouchCancelled, "lost"}, {EventType::PenLeave, "leave"}};
}  // namespace

std::string pen_line(const PenSample& sample) {
    const Event& e = sample.event;
    std::string_view kind;
    for (const Kind& k : kKinds) if (k.type == e.type) kind = k.name;
    char line[256];
    (void)std::snprintf(line, sizeof line, "%.3f %.*s %.9g %.9g %.9g %.9g %.9g %.9g", sample.ms, static_cast<int>(kind.size()), kind.data(), static_cast<double>(e.x), static_cast<double>(e.y),
                        static_cast<double>(e.pressure), static_cast<double>(e.tilt_x), static_cast<double>(e.tilt_y), static_cast<double>(e.turn));
    std::string out = line;
    if (e.eraser) out += " eraser";
    if (e.barrel) out += " barrel";
    if (e.upper) out += " upper";
    return out;
}

bool read_pen_stroke(std::string_view text, std::vector<PenSample>& out, std::string& error) {
    out.clear();
    int number = 0;
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        std::string line(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        ++number;
        if (const std::size_t note = line.find('#'); note != std::string::npos) line.resize(note);
        std::vector<std::string> words;
        for (std::size_t at = line.find_first_not_of(" \t\r"); at != std::string::npos; at = line.find_first_not_of(" \t\r", at)) {
            const std::size_t stop = std::min(line.find_first_of(" \t\r", at), line.size());
            words.push_back(line.substr(at, stop - at));
            at = stop;
        }
        if (words.empty()) continue;
        PenSample s;
        s.event.pointer_kind = PointerKind::Pen;
        bool good = words.size() >= 8;
        const auto real = [&](std::size_t i) {
            if (!good) return 0.0;
            char* stop = nullptr;
            const double v = std::strtod(words[i].c_str(), &stop);
            good = good && *stop == 0 && std::isfinite(v);
            return v;
        };
        s.ms = real(0);
        bool named = false;
        for (const Kind& k : kKinds) if (good && k.name == words[1]) { s.event.type = k.type; named = true; }
        s.event.x = static_cast<float>(real(2));
        s.event.y = static_cast<float>(real(3));
        s.event.pressure = static_cast<float>(real(4));
        s.event.tilt_x = static_cast<float>(real(5));
        s.event.tilt_y = static_cast<float>(real(6));
        s.event.turn = static_cast<float>(real(7));
        for (std::size_t i = 8; i < words.size(); ++i) {
            bool* const flag = words[i] == "eraser" ? &s.event.eraser : words[i] == "barrel" ? &s.event.barrel : words[i] == "upper" ? &s.event.upper : nullptr;
            if (flag != nullptr) *flag = true; else named = false;
        }
        if (!good || !named) { error = "line " + std::to_string(number) + " is no point of a pen: milliseconds, kind, x, y, pressure, tilt right, tilt down, turn"; return false; }
        out.push_back(s);
    }
    return true;
}

namespace {
void print(const PenSample& s) { std::printf("%s\n", pen_line(s).c_str()); }

// A window that takes the pen and nothing else; it ends with the window, the time or Escape.
int watch(double seconds, std::string& record) {
    if (!init()) {
        core::emit(core::Severity::Error, "platform", "input pen: no window system here, so no pen reaches this program");
        return 1;
    }
    WindowDesc desc;
    desc.title = "Pen: draw here, Escape ends";
    desc.width = desc.height = 720;
    desc.background[0] = desc.background[1] = desc.background[2] = 0.16f;
    const WindowId window = create_window(desc);
    const std::int64_t began = monotonic_ns();
    std::vector<Event> events;
    bool open = window != 0, pen = false;
    std::uint32_t tablet = 0;
    while (open) {
        const double left = seconds > 0 ? seconds - static_cast<double>(monotonic_ns() - began) / 1e9 : 1.0;
        if (left <= 0) break;
        wait_events(std::min(left, 1.0));
        events.clear();
        (void)poll_events(events);
        for (const Event& e : events) {
            if (e.type == EventType::WindowClose || e.type == EventType::Quit || (e.type == EventType::KeyDown && e.key == Key::Escape)) open = false;
            if (!pen_event(e)) continue;
            if (!std::exchange(pen, true) || e.tablet != tablet) {
                tablet = e.tablet;
                const PenTablet from = pen_tablet(tablet);
                const std::string note = "# tablet " + from.key + ", " + from.name;
                std::printf("%s\n", note.c_str());
                record += note + "\n";
            }
            const PenSample s{static_cast<double>(monotonic_ns() - began) / 1e6, e};
            print(s);
            record += pen_line(s) + "\n";
        }
        (void)std::fflush(stdout);
    }
    shutdown();
    if (window == 0) { core::emit(core::Severity::Error, "platform", "input pen: no window opened"); return 1; }
    if (!pen) core::emit(core::Severity::Warning, "platform", "input pen: no pen sent anything; a tablet without its driver is a mouse");
    return 0;
}

int cmd_input(std::span<const std::string_view> args) {
    const auto wrong = [](const std::string& why) { core::emit(core::Severity::Error, "platform", "input: " + why); return 2; };
    bool watches = false;
    std::string record, read;
    double seconds = 0;
    if (args.empty() || args[0] != "pen") return wrong("expected pen");
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--watch") { watches = true; continue; }
        if (i + 1 >= args.size() || (a != "--record" && a != "--read" && a != "--seconds")) return wrong("unknown argument or no value: " + std::string(a));
        const std::string value(args[++i]);
        if (a == "--record") { record = value; continue; }
        if (a == "--read") { read = value; continue; }
        char* stop = nullptr;
        seconds = std::strtod(value.c_str(), &stop);
        if (*stop != 0 || !(seconds > 0) || !std::isfinite(seconds)) return wrong("--seconds takes a number above 0");
    }
    if (watches == !read.empty() || (!watches && !record.empty())) return wrong("pen takes either --watch, with --record if you like, or --read");
    std::string text, error;
    if (watches) {
        const int code = watch(seconds, text);
        if (code != 0 || record.empty()) return code;
        if (write_text(record, text)) return 0;
        core::emit(core::Severity::Error, "platform", "input pen: cannot write " + record);
        return 1;
    }
    std::vector<PenSample> samples;
    if (!read_text(read, text)) error = "cannot read " + read;
    else if (!read_pen_stroke(text, samples, error)) error = read + ": " + error;
    if (!error.empty()) { core::emit(core::Severity::Error, "platform", "input pen: " + error); return 1; }
    for (const PenSample& s : samples) print(s);
    return 0;
}
}  // namespace
}  // namespace jage::platform

JAGE_COMMAND("input", "platform", "shows what a pen sends, records it as a stroke and prints a recorded one",
             "pen --watch [--seconds <n>] [--record <file>] | pen --read <file>", &jage::platform::cmd_input, None,
             {.values = "seconds", .paths = "record read", .flags = "watch"});
