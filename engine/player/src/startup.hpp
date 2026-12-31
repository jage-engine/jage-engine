#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/player/player.hpp"

// The start's timeline (manual 26, "Startup"): named marks after the kernel created the process, logged and reported.
namespace jage::player::startup {

// Any thread; the first mark of a name counts. `at` is a monotonic time, 0: now.
void mark(std::string_view event, std::int64_t at = 0);
[[nodiscard]] bool marked(std::string_view event);
// `fn` runs once on the thread that marks `event`, at once when it is marked already; the next begin_run drops it.
void on_mark(std::string_view event, std::function<void()> fn);
// What a built game's check has hashed, read at device_created, first_frame_presented and ready, and by sample("end").
void set_sampler(std::function<core::json::Value()> sampler);
void sample(std::string_view at);
// The packages a built game has read and the pack chunks its background check has hashed so far (--frame-times); 0 and 0 without one.
struct ContentChecks { std::uint64_t packages = 0, background_chunks = 0; };
void set_check_counter(std::function<ContentChecks()> counter);
[[nodiscard]] ContentChecks content_checks();
// The samples by mark, in the order they were taken; empty without a sampler.
[[nodiscard]] core::json::Value samples();
// The marks in the order of their times.
[[nodiscard]] std::vector<StartupEvent> events();
// A run that follows another in one process (an MCP server, the test scene) starts an empty timeline.
void begin_run();
void end_run();
// While on, every mark is one Info line of the subsystem "startup"; turning it on writes the marks made before.
void set_logging(bool on);
// A derivation key as the shader cache names it: 16 hex digits.
[[nodiscard]] std::string key_hex(std::uint64_t key);
// The report of --startup-report: the marks in milliseconds and the first pixel.
[[nodiscard]] core::json::Value report_json(const Report& report);

}  // namespace jage::player::startup
