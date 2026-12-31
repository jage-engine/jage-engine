// `jage anim-rewind`: a figure's recorded seconds without the editor (manual chapter 32, "Rewind").
#include <charconv>
#include <cstdio>

#include "jage/animation/rewind.hpp"
#include "jage/core/command.hpp"
#include "jage/platform/file.hpp"

namespace jage::animation::rewind {
namespace {

constexpr std::uint64_t kMostFileBytes = std::uint64_t{1} << 30;

int cmd_anim_rewind(std::span<const std::string_view> args) {
    std::string_view path;
    std::optional<std::uint64_t> step;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--json") json = true;
        else if (args[i] == "--tick" && i + 1 < args.size()) {
            const std::string_view text = args[++i];
            std::uint64_t v = 0;
            if (const auto [end, bad] = std::from_chars(text.data(), text.data() + text.size(), v); bad != std::errc{} || end != text.data() + text.size()) {
                std::printf("--tick wants a number, not %s\n", std::string(text).c_str());
                return 2;
            }
            step = v;
        } else if (!args[i].starts_with("--") && path.empty()) path = args[i];
        else {
            std::printf("unknown argument %s\n", std::string(args[i]).c_str());
            return 2;
        }
    }
    if (path.empty()) {
        std::fputs(core::usage_text(*core::find_command("anim-rewind")).c_str(), stdout);
        return 2;
    }
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(path, kMostFileBytes, bytes)) {
        std::printf("cannot read %s\n", std::string(path).c_str());
        return 1;
    }
    Recording r;
    std::string error;
    if (!read(bytes, r, error)) {
        std::printf("%s: %s\n", std::string(path).c_str(), error.c_str());
        return 1;
    }
    if (step) {
        std::size_t at = 0;
        while (at < r.ticks.size() && r.ticks[at].step != *step) ++at;
        if (at == r.ticks.size()) {
            if (r.ticks.empty()) std::printf("the recording holds no tick\n");
            else std::printf("the recording holds the ticks %llu to %llu\n", static_cast<unsigned long long>(r.ticks.front().step), static_cast<unsigned long long>(r.ticks.back().step));
            return 1;
        }
        if (json) {
            core::command_result(core::json::write(tick_json(r, at)));
            return 0;
        }
        std::string text = "tick " + std::to_string(*step) + "\n";
        for (const Fact& f : describe(r, at)) text += "  " + (f.label.empty() ? f.text : f.label + ": " + f.text) + "\n";
        for (const Ranked& row : r.rows_of(r.ticks[at])) text += "    " + row_text(r, r.ticks[at], row) + "\n";
        core::command_result(text);
        return 0;
    }
    if (json) {
        core::command_result(core::json::write(summary_json(r)));
        return 0;
    }
    char head[256];
    std::snprintf(head, sizeof head, "%.1f s, %zu ticks, %zu frames, %zu bones", static_cast<double>(r.seconds()), r.ticks.size(), r.frames.size(), r.bones.size());
    std::string text = r.figure + ": " + head + ", from " + r.engine + "\n";
    for (const Cut& c : cuts(r)) {
        std::snprintf(head, sizeof head, "%7.2f s  ", r.at(r.ticks[c.tick].step, 1));
        text += head + c.what + "\n";
        if (!c.why.empty()) text += "           " + c.why + "\n";
    }
    core::command_result(text);
    return 0;
}

}  // namespace
}  // namespace jage::animation::rewind

JAGE_COMMAND("anim-rewind", "animation", "reads a figure's recorded seconds: every take it changed to with its cost and the reason, or one tick with the best rows of its search",
             "<file.animrewind> [--tick <number>] [--json]", jage::animation::rewind::cmd_anim_rewind, None,
             {.values = "tick", .flags = "json", .first = 1});
