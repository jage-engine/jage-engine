#pragma once
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/player.hpp"

namespace jage::player::detail {

// What a frame is asked to make a picture of: a capture, a script's capture, the --screenshot frame, a photo, the recording's due slot.
struct PictureAsk { bool wall = false, capture = false, script_capture = false, screenshot_frame = false, photo = false, record_due = false, clip_active = false; };
// On the wall clock such a frame lays out and paints its UI on the fixed path; on a fixed clock every frame does.
[[nodiscard]] inline bool needs_picture(const PictureAsk& a) noexcept { return a.capture || a.script_capture || a.screenshot_frame || a.photo || a.record_due; }
[[nodiscard]] inline bool picture_frame(const PictureAsk& a) noexcept { return a.wall && needs_picture(a); }
// What a screenshot lacks when `jobs` shaders and pipelines were still in the making as it was taken; empty with none.
[[nodiscard]] inline std::string unfinished_picture(const std::string& path, std::uint64_t frame, std::uint64_t jobs) {
    if (jobs == 0) return {};
    return path + " shows frame " + std::to_string(frame) + ", taken while " + std::to_string(jobs) + " shaders and pipelines were still being made: what they draw is missing from it. More --frames or --fixed-hz 60 shows it (manual 26)";
}

// The command-line options `jage play` and a built player share; false with `error` on a bad value, `consumed` when it took args[i].
bool parse_option(std::span<const std::string_view> args, std::size_t& i, Options& out, bool& consumed, std::string& error);
// Checks --bench-record, --bench-case and --bench-warmup against --frames and --fixed-hz; false with the reason on refusal.
[[nodiscard]] bool validate_bench_options(const Options& options, std::string& error);
// Extra CLI-only path options of `jage play` checked alongside Options.
struct ExtraOutputPaths {
    std::string compare_given, compare_resolved;
    std::string write_reference_given, write_reference_resolved;
};
[[nodiscard]] bool validate_load_options(const Options& options, std::string& error, const ExtraOutputPaths* extra = nullptr);
// Checks every output-file option (and --compare) before the first frame; false with `error` naming option, path and reason.
[[nodiscard]] bool validate_output_options(const Options& options, std::string& error, bool data_path_ready = true, const ExtraOutputPaths* extra = nullptr);
// A drawable scale as the argument gives it: a JSON number from 0.25 to 1, no whitespace, no hex float; false leaves `out`.
[[nodiscard]] bool parse_drawable_scale(std::string_view text, float& out);
// --safe-insets top,right,bottom,left in window points: four numbers of 0 or more in the JSON syntax, as `jage ui layout --safe-insets`; false leaves `out`.
[[nodiscard]] bool parse_safe_insets(std::string_view text, platform::SafeArea& out);
[[nodiscard]] std::string project_late_input(const core::json::Value* player, bool& out);
// project.json's player.drawable_scale into `out` (1 when unset or refused); the issue's text when it is no number or out of range.
[[nodiscard]] std::string project_drawable_scale(const core::json::Value* player, float& out);
// The drawable scale of a run: the argument over the project's value.
[[nodiscard]] float run_drawable_scale(const Options& options, float project) noexcept;
// project.json's product name (Unity's productName), the project's name when it has none, empty when the folder has no project.
// and player.crash_records and player.android_data_folder, each untouched without one
[[nodiscard]] std::string product_name(std::string_view project, bool* crash_records = nullptr, std::string* android_data_folder = nullptr);
// The audio device a run opens: the asked one; else offline when a --fixed-hz run records sound (lockstep with the frames); else null on CI or without a window.
[[nodiscard]] std::string audio_device(const Options& o, bool ci);
// The player's graphics.json in the persistent data folder; empty for image, recording and bench runs, which keep to the project's keys.
[[nodiscard]] std::string graphics_file(const Options& o, bool bench = false);
// What the first start's check reads as a frame's time on the graphics chip: the chip's own, which a test replaces; null takes that back.
[[nodiscard]] std::uint64_t first_start_gpu_ns(std::uint64_t chips) noexcept;
void set_first_start_clock(std::uint64_t (*read)(std::uint64_t chips)) noexcept;
// A built player's --input: a relative path that the working directory does not hold is looked up in the game's layout (build.loose puts it
// there: an app bundle's resources, a desktop game's folder); otherwise the path as given.
[[nodiscard]] std::string packed_input(const std::string& input, const std::string& layout);

// The first console line of a built player: "jage <engine commit> game <project> build <id> content <id> engine <the manifest's engine>",
// "game none" without a manifest; ids at 12 digits. The manifest is read as it lies, before its signature is checked.
[[nodiscard]] std::string identity_line(std::string_view engine_commit, const core::json::Value* manifest);
// The lines a command's console has at Info: an operator's erase, an engine part's download and a run that waits for a debugger.
[[nodiscard]] inline bool always_shown(core::Severity severity, std::string_view subsystem) noexcept { return severity == core::Severity::Info && (subsystem == "audit" || subsystem == "engine-part" || subsystem == "debugger"); }
// Whether the console of a run shows a message; an operator's audit line, an engine part's download and a wait for a debugger show at every level, and so does a Fatal.
[[nodiscard]] bool console_shows(core::Severity severity, std::string_view subsystem, bool game_line, std::optional<core::Severity> level) noexcept;
// Whether somebody watches the run: a window on the wall clock that neither ends by itself nor is scripted.
[[nodiscard]] bool watched(const Options& options) noexcept;
// Whether the window opens inside its screen's work area, smaller where there is no room: a run somebody watches at the project's own size.
[[nodiscard]] bool fits_work_area(const Options& options) noexcept;
// What the options say about a run's window; the title, the size and the fill come from the project.
[[nodiscard]] platform::WindowDesc game_window(const Options& options) noexcept;
// Whether the run measures, writes pictures by frame, asks a build's shaders or has no window: what it makes is finished, a shader's check included, before it goes on.
[[nodiscard]] bool exact_run(const Options& options) noexcept;
// Whether the run has a window and no server role or profile.
[[nodiscard]] bool windowed_options(const Options& options, const core::json::Value* manifest = nullptr);
// Whether a fatal exit may open a modal dialog, which waits for a click: a windowed run somebody watches, without --batch-mode.
[[nodiscard]] bool interactive_options(const Options& options, const core::json::Value* manifest = nullptr);
// Whether a run honours the fault switches: an unbuilt project (jage play, a development layout) or a development build; a release build never.
[[nodiscard]] bool reads_fault_switches(const Options& options) noexcept;
[[nodiscard]] bool interactive_argv(std::span<const std::string_view> args, const Options* options = nullptr, const core::json::Value* manifest = nullptr);
[[nodiscard]] constexpr std::string_view memory_budget_tier(std::string_view tier) noexcept {
    if (tier == "deck") return "low";
    if (tier == "low" || tier == "medium" || tier == "high") return tier;
    return {};
}

// Format the JSON report shared by the built player, play and serve.
[[nodiscard]] core::json::Value report_json(const Report& report);
// The end of a program that ran an Options::ends_process census: its output, its last step (platform::progress_done), and no destructor.
[[noreturn]] void end_census(int code) noexcept;
// Usage text printed by a built player for --help / -h.
[[nodiscard]] std::string built_player_usage();
// Format jage-memory-1 JSON for --memory and jage memory.
[[nodiscard]] core::json::Value memory_report_json(const Report& report);

}  // namespace jage::player::detail
