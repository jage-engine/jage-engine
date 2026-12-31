#pragma once
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/bench.hpp"

namespace jage::platform {

// Batch mode: no windows or dialogs; `--batch-mode` on the jage command line or JAGE_BATCH=1.
[[nodiscard]] bool batch_mode();
void set_batch_mode(bool on) noexcept;

// The inactive state: the platform says the user is elsewhere for a moment (Android onPause) or the process is suspended (below);
// independent of window visibility or keyboard focus; safe to read on device threads.
[[nodiscard]] bool application_suspended() noexcept;
// The count of ends of the inactive state; a changed count tells a pause and a resume happened between two reads.
[[nodiscard]] std::uint64_t application_resumes() noexcept;
// A listener runs on the thread that changes the inactive state, at the change (on Android inside onPause and onResume); one per key, null removes it.
using SuspendListener = void (*)(bool suspended, void* user);
void set_suspend_listener(const void* key, SuspendListener listener, void* user);
// The GPU hold of iOS's background, where GPU work ends the app (manual 04, "The GPU hold"): while held, every GPU submission waits at
// begin_gpu_submit and the frame loop parks in hold_gpu_work; an app that ends in the background refuses GPU work instead. No other platform holds.
[[nodiscard]] bool gpu_hold_requested() noexcept;  // held and not refused
std::int64_t hold_gpu_work() noexcept;            // the frame loop: blocks while held or until a wake; the nanoseconds it held
[[nodiscard]] bool begin_gpu_submit() noexcept;   // a backend before a submission: waits while held; false: refused, submit nothing
void end_gpu_submit() noexcept;                   // after a submission begin_gpu_submit let through
[[nodiscard]] bool gpu_work_refused() noexcept;
[[nodiscard]] std::uint64_t gpu_submissions() noexcept;  // every submission begin_gpu_submit let through

// Suspension (manual 04, "Suspend and resume"): the process is Active, Inactive (above) or Suspended, each implying the one before.
// Suspended: about to stop running for an unknown time or stopped; a Suspending event goes out at its start, Resumed at its end.
enum class SuspendCause : std::uint8_t { SystemSleep, Background, Injected };
struct SuspendNotice {
    SuspendCause cause = SuspendCause::SystemSleep;
    std::int64_t budget_ns = 0;   // what the system documents for its notification, less the margin; 0: the system names none
    std::uint64_t serial = 0;     // counts the suspensions of the process, from 1
    std::int64_t began_ns = 0;    // monotonic_ns when the system's notice came, also when the handler runs later
};
// The host's handler: runs once per suspension on the thread that polls events, inside the system's notification, before the process may stop.
using SuspendHandler = void (*)(const SuspendNotice& notice, void* user);
void set_suspend_handler(SuspendHandler handler, void* user) noexcept;  // one; null removes it

struct SuspendState {
    bool suspended = false;            // between a Suspending and its Resumed
    SuspendCause cause = SuspendCause::SystemSleep;
    std::uint64_t suspends = 0, resumes = 0, unannounced = 0;  // unannounced: Resumed that no Suspending came before
    std::int64_t last_slept_ns = 0;    // of the last Resumed
    std::int64_t last_counted_ns = 0;  // how much of it monotonic_ns counted
    std::int64_t budget_ns = 0;        // of the platform's notification, 0: none
    std::int64_t began_ns = 0;         // monotonic_ns at the last suspension's notice
};
[[nodiscard]] SuspendState suspend_state() noexcept;  // any thread, a copy
// Blocks the polling thread while suspended, until Resumed is pending, an event is queued or wake_events is called; returns the monotonic nanoseconds it blocked.
std::int64_t wait_while_suspended() noexcept;

// The run before this one ended while suspended (the system ended a stopped app, the battery ran out): the same answer for the whole
// start, with the wall time of that suspension. The first call reads and removes <persistent_data_path>/run-state.json.
[[nodiscard]] bool previous_run_ended_suspended(std::int64_t* suspended_wall_ns = nullptr);
// The host's handler after the game saved: writes that marker (real causes; an injected suspension only with JAGE_RUN_STATE=1); null removes it.
void set_run_state_marker(const SuspendNotice* notice, bool saved);

// The project folder a host opened (Application.dataPath); the executable's directory when none was set.
[[nodiscard]] std::string data_path();
void set_data_path(std::string_view path);
// Where a project's build.loose files lie: the build folder in a built player (an APK's assets, a bundle's Contents/Resources), data_path() otherwise.
[[nodiscard]] std::string loose_data_path();
// Explicitly configured loose data root (empty when no host set one; never falls back to executable_directory()).
[[nodiscard]] std::string configured_loose_data_path();
void set_loose_data_path(std::string_view path);

// The name saves and caches are filed under (Application.productName); kEngineFolder until a game sets its own.
[[nodiscard]] std::string application_name();
void set_application_name(std::string_view name);
// The folder of a game's saves below an Android app's files; the player renames the folder it wrote last to this name.
inline constexpr std::string_view kPersistentFolder = "jage-persistent";
// player.android_data_folder: another name for it, empty for kPersistentFolder; a name that is no plain folder name changes nothing.
void set_android_data_folder(std::string_view name);
[[nodiscard]] bool valid_android_data_folder(std::string_view name) noexcept;
// The part a process plays in its game. On macOS, Linux and Windows it names the process's folder below the product's user data and cache,
// so a dedicated server, a host and clients of one game on one machine never share a log, a crash record or a save (manual 04, "Role folders").
enum class ProcessRole : std::uint8_t { Client, Host, Server };
[[nodiscard]] std::string_view process_role_name(ProcessRole role) noexcept;  // "client", "host", "server"
[[nodiscard]] bool parse_process_role(std::string_view text, ProcessRole& out) noexcept;
[[nodiscard]] ProcessRole process_role();
void set_process_role(ProcessRole role);  // releases a claimed folder of another role
// The role whose first instance takes the files from before role folders: Client, a server build's Server; any other moves crash records only.
[[nodiscard]] ProcessRole layout_heir();
void set_layout_heir(ProcessRole role);

// Locks the first role folder no other process holds (client, client-2 ... client-64) until the name or role changes, and moves the files
// from before role folders of the user data, its cache and `also` once (manual 04). False with an Error when all are held; Android and iOS take none.
[[nodiscard]] bool claim_role_folder(std::string_view also = {});
// A play that claims no role folder (the editor's) leaves the mark that this folder in the user's data is the game's (manual 04, "The game's folders").
void mark_game_folder();
// The same for a tool that writes a game's settings before its first start: a folder that holds no file yet is the game's from then on.
void mark_new_game_folder(std::string_view product);
// This process's folder name: "client", "client-2", "server"; empty on Android and iOS.
[[nodiscard]] std::string role_folder();
// `base` with role_folder() below it, created; `base` itself on Android and iOS.
[[nodiscard]] std::string role_folder_in(std::string_view base);
// The folder the first process of a role of `product` writes: where a tool reads a game's preferences and graphics settings from outside it.
[[nodiscard]] std::string role_data_directory(std::string_view product, ProcessRole role = ProcessRole::Client);
// JAGE_GAME_DATA_DIR when it names an absolute folder: a game's data (data/<name>) and cache (cache/<name>) live there, the engine's stay the user's; empty otherwise.
[[nodiscard]] std::string game_data_root_override();
[[nodiscard]] std::string persistent_data_path();  // Application.persistentDataPath: role_folder_in(user_data_directory(name)); on Android the package's, whatever the name
[[nodiscard]] std::string temporary_cache_path();  // Application.temporaryCachePath: role_folder_in(user_cache_directory(name))
// The folder the user takes files from (photos, recordings): Android's app-specific external files folder, elsewhere persistent_data_path().
[[nodiscard]] std::string shared_data_path();

// Application.targetFrameRate: frames per second the loop holds when vsync is off; -1 (or 0) leaves the pacing to the platform.
[[nodiscard]] int target_frame_rate() noexcept;
void set_target_frame_rate(int hz) noexcept;
// QualitySettings.vSyncCount: 0 presents at once, 1 to 4 wait that many vertical blanks (rhi swapchains).
[[nodiscard]] int vsync_count() noexcept;
void set_vsync_count(int count) noexcept;
[[nodiscard]] bool late_input() noexcept;
void set_late_input(bool enabled) noexcept;

// Screen.sleepTimeout NeverSleep (player.keep_screen_on): the display stays lit while on, where the platform has a switch (manual 04, "Screen on").
[[nodiscard]] bool keep_screen_on() noexcept;
bool set_keep_screen_on(bool on) noexcept;
[[nodiscard]] bool keep_screen_on_supported() noexcept;

// Android's Back (manual 04, "Back"): Escape with Event::back set; a Back no consumer took by the next poll runs the platform's
// default (the task moves to the back) while back_default() holds (player.back_default, on unless the game turns it off).
[[nodiscard]] bool back_default() noexcept;
void set_back_default(bool on) noexcept;
void take_back() noexcept;  // the frame's Back found a consumer: the UI's cancel, a field or pad that closed, a key handler that prevented it

// iOS and Mac Catalyst: Display starts a frame on its display tick or at once when the tick passed; QueueAware (--pacing queue-aware) starts a
// late one on the next tick and holds a start while the frame two back is not on the screen (manual 04, "A late frame"). Other platforms ignore it.
enum class FramePacing : std::uint8_t { Display, QueueAware };
[[nodiscard]] FramePacing frame_pacing() noexcept;
void set_frame_pacing(FramePacing pacing) noexcept;

// iOS and Mac Catalyst: --pacing-trace keeps the pacing events of the last `frames` frames, 0 ends it; the lines at the run's end. Elsewhere none.
void set_pacing_trace(std::uint32_t frames);
[[nodiscard]] std::vector<std::string> pacing_trace_lines();
void note_unpaced_frame() noexcept;  // a frame that did not wait in pace_frame (slept, held or ran on): --pacing-trace marks it
// Lines the platform layer keeps for a run's console (iOS: the thermal state, the pacing reports), each taken once; empty elsewhere.
[[nodiscard]] std::vector<std::string> take_console_notes();

// End of a frame: with vsync off (`displayed` false, a run with no window: whatever the vsync count says) and a target frame rate, sleeps the rest of 1 / rate;
// on Android with vsync on, waits for the display tick vsync_count refreshes after the frame before's; on iOS with vsync or a target rate, the display link's tick (manual 04); the ns slept.
std::int64_t pace_frame(std::int64_t frame_start_ns, bool displayed = true) noexcept;
// The refresh period of the display that paces the frames: iOS and Mac Catalyst with vsync or a target rate, the running display link's tick;
// macOS with vsync, the screen of the window while it is seen. 0 when no display paces them or the platform cannot say (manual 04, "Frame pacing").
[[nodiscard]] std::int64_t display_period_ns(std::uint32_t window) noexcept;

// Time.realtimeSinceStartup: nanoseconds on the monotonic clock since the platform layer started.
[[nodiscard]] std::int64_t realtime_since_startup_ns() noexcept;
// Preferences (PlayerPrefs): text values by key in <persistent_data_path>/preferences.json, read on first use; save_preferences
// writes the file atomically, as the next start reads it.
[[nodiscard]] std::optional<std::string> preference(std::string_view key);
void set_preference(std::string_view key, std::string_view value);
void delete_preference(std::string_view key);  // an empty key removes every preference
[[nodiscard]] bool save_preferences();
// A tool visiting a project gets its own preference cache on the calling thread; the process's own where `product` is the running game.
int with_preferences(std::string_view product, const std::function<int()>& visit);
// SystemInfo: the processor's marketing name, the machine model, the physical memory; empty or 0 where the OS does not say.
[[nodiscard]] std::string processor_name();
[[nodiscard]] std::string device_model();
[[nodiscard]] std::uint64_t physical_memory_bytes() noexcept;
// What this process may hold of it (manual 04, "Memory of a container"): what sizes processes side by side reads this, a report of the machine physical_memory_bytes().
struct MemoryAllowance {
    std::uint64_t physical = 0;  // the machine's, 0 where the system does not say
    std::uint64_t limit = 0;     // the container's (Linux cgroup), 0 without one
    [[nodiscard]] bool limited() const noexcept { return limit != 0 && (physical == 0 || limit < physical); }
    [[nodiscard]] std::uint64_t bytes() const noexcept { return limited() ? limit : physical; }
};
[[nodiscard]] MemoryAllowance memory_allowance() noexcept;
// What the system could give this process now without taking it from another: free pages, those of files it can drop, no more than its container leaves.
// Asked anew at every call; none where the system does not say.
[[nodiscard]] std::optional<std::uint64_t> free_memory_bytes() noexcept;
// The operating system's name and version ("macOS 27.2.1", "Linux 6.8.0-49-generic", "Windows 10.0.26100"); empty where it does not say.
[[nodiscard]] std::string os_version();
// CPU time this process used, all its threads together, in nanoseconds; -1 where the system does not say.
[[nodiscard]] std::int64_t process_cpu_ns() noexcept;
// Busy and total CPU time of every core together since the system started, in nanoseconds; known false where the system does not say.
struct SystemCpuTimes {
    std::int64_t busy_ns = 0, total_ns = 0;
    bool known = false;
};
[[nodiscard]] SystemCpuTimes system_cpu_times() noexcept;
// How hot the machine runs (macOS: NSProcessInfo.thermalState); Unknown where the system does not say.
[[nodiscard]] core::ThermalState thermal_state() noexcept;
// Where the machine's power comes from (manual 04, "Power source"); Unknown where the system does not say.
enum class PowerSource : std::uint8_t { Unknown, Mains, Battery };
[[nodiscard]] PowerSource power_source() noexcept;

}  // namespace jage::platform
