#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/player/player.hpp"

// A built game as the system's screensaver (manual 26, "Screensavers"): Windows starts <Name>.scr with /s, /p <hwnd> or /c, macOS loads
// <Name>.saver into its screensaver host, which hands over a view.
namespace jage::player::screensaver {

enum class Mode : std::uint8_t {
    None,      // not a screensaver start
    Full,      // /s: full screen over every display
    Preview,   // /p <hwnd>: the small live picture in the system's dialog
    Settings,  // /c, or no argument: the settings dialog
    Password,  // /a: the password change of old Windows versions, which a game has none of
};
struct Request {
    Mode mode = Mode::None;
    void* host = nullptr;  // Preview: the dialog's window (Windows) or the saver's view (macOS, Full too); Settings: the dialog's owner, or none
};
// Windows' screensaver words (/s, /p <hwnd>, /p:<hwnd>, /c, /c:<hwnd>, /a, - for /, any case); none at all asks for the settings.
[[nodiscard]] bool parse_arguments(std::span<const std::string_view> args, Request& out, std::string& error);
// Whether the executable is a screensaver: its file name ends in .scr (any case).
[[nodiscard]] bool screensaver_executable(std::string_view path) noexcept;
// The screensaver's name: the program's file name without .scr (a saver bundle's program is named as the game).
[[nodiscard]] std::string saver_name(std::string_view program);
// A saver bundle's view (Full, or Preview in System Settings) hands its NSView over to the next start(), which main_entry calls.
void host_request(const Request& request);

// What the person chose in the settings dialog or sheet.
struct Settings {
    std::string quality = "high";  // low, medium or high: the run's quality tier
    bool sound = true;
    bool interaction = true;       // the game answers the pointer; off: it runs on its own
};
inline constexpr std::string_view kQualities[] = {"low", "medium", "high"};
// <user data directory of the name>/screensaver.json; a missing or unreadable file gives the defaults.
[[nodiscard]] std::string settings_file(std::string_view name);
[[nodiscard]] Settings read_settings(std::string_view file);
[[nodiscard]] bool write_settings(std::string_view file, const Settings& settings, std::string& error);
[[nodiscard]] std::string settings_json(const Settings& settings);
[[nodiscard]] bool parse_settings(std::string_view text, Settings& out);

// The game's own words of a screensaver run, after the player's command line (Application.CommandLineArgs):
// --screensaver always, --screensaver-preview in the preview, --interaction=off when the settings or the host give no input.
[[nodiscard]] std::vector<std::string> game_arguments(Mode mode, const Settings& settings, bool input);
// A screensaver run's options: no splash, the settings' tier and sound, into the host's view when there is one, else a full run over every
// display, and the target frame rate over vsync.
void apply(const Request& request, const Settings& settings, Options& options);
// Whether the display's vsync paces a run's frames in place of the target frame rate: never for a screensaver run, nor for a window nobody sees.
[[nodiscard]] bool paced_by_display(const Options& options, std::uint32_t window);

// The game's words of the application of a screensaver build: the process's arguments with --screensaver-app after their "--".
[[nodiscard]] std::vector<std::string> application_arguments(std::span<const std::string_view> args);
// Called for a run that is no screensaver run: sets the process's arguments to application_arguments when the layout holds
// build::kScreensaverMarker, the file a --screensaver build ships.
void mark_application(int argc, char** argv);

// The settings dialog (Windows); false when cancelled or where the platform has none, `settings` unchanged then.
[[nodiscard]] bool settings_dialog(std::string_view title, Settings& settings, void* parent);

// A built player started as <Name>.scr with Windows' words: true when the start ends here with `exit_code` (the settings dialog, /a, a
// wrong word); false to run, `request` then names the run (None: no screensaver start) and `settings` what applies to it.
[[nodiscard]] bool start(int argc, char** argv, Request& request, Settings& settings, int& exit_code);

}  // namespace jage::player::screensaver
