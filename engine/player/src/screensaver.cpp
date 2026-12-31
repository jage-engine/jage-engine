// Screensaver starts of a built player (manual 26, "Screensavers"): Windows' command line, the settings file, the run's options.
#include "jage/player/screensaver.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/build/app.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"

namespace jage::player::screensaver {
namespace {
std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
Request g_hosted;  // the request a saver bundle's view made for the next start()
}  // namespace

std::string saver_name(std::string_view program) {
    std::string name(platform::file_name(program));
    if (screensaver_executable(name)) name.resize(name.size() - 4);
    return name;
}

void host_request(const Request& request) { g_hosted = request; }

bool screensaver_executable(std::string_view path) noexcept {
    return path.size() > 4 && lower(path.substr(path.size() - 4)) == ".scr";
}

bool parse_arguments(std::span<const std::string_view> args, Request& out, std::string& error) {
    out = Request{};
    if (args.empty()) { out.mode = Mode::Settings; return true; }
    const std::string first = lower(args[0]);
    if (first.size() < 2 || (first[0] != '/' && first[0] != '-')) { error = "a screensaver takes /s, /p <window>, /c or /a, not " + std::string(args[0]); return false; }
    const char word = first[1];
    std::string_view handle;
    if (first.size() > 3 && first[2] == ':') handle = args[0].substr(3);
    else if (first.size() != 2) { error = "a screensaver takes /s, /p <window>, /c or /a, not " + std::string(args[0]); return false; }
    else if (args.size() > 1) handle = args[1];
    switch (word) {
        case 's': out.mode = Mode::Full; return true;
        case 'a': out.mode = Mode::Password; return true;
        case 'c':
            out.mode = Mode::Settings;
            if (!handle.empty() && !platform::parse_host_handle(handle, out.host)) out.host = nullptr;  // the dialog then has no owner
            return true;
        case 'p':
            out.mode = Mode::Preview;
            if (handle.empty() || !platform::parse_host_handle(handle, out.host)) { error = "/p takes the preview's window handle"; return false; }
            return true;
        default: break;
    }
    error = "a screensaver takes /s, /p <window>, /c or /a, not " + std::string(args[0]);
    return false;
}

std::string settings_file(std::string_view name) { return platform::join(platform::user_data_directory(name), "screensaver.json"); }

bool parse_settings(std::string_view text, Settings& out) {
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) return false;
    Settings s;
    if (const core::json::Value* q = v.find("quality"); q != nullptr && q->type() == core::json::Type::String) {
        const std::string tier = q->as_string();
        if (std::find(std::begin(kQualities), std::end(kQualities), tier) != std::end(kQualities)) s.quality = tier;
    }
    if (const core::json::Value* b = v.find("sound"); b != nullptr && b->type() == core::json::Type::Bool) s.sound = b->as_bool();
    if (const core::json::Value* b = v.find("interaction"); b != nullptr && b->type() == core::json::Type::Bool) s.interaction = b->as_bool();
    out = s;
    return true;
}

std::string settings_json(const Settings& s) {
    core::json::Object o;
    o.emplace_back("quality", core::json::Value(s.quality));
    o.emplace_back("sound", core::json::Value(s.sound));
    o.emplace_back("interaction", core::json::Value(s.interaction));
    return core::json::write(core::json::Value(std::move(o))) + "\n";
}

Settings read_settings(std::string_view file) {
    Settings s;
    std::string text;
    if (platform::read_text(file, text) && !parse_settings(text, s)) core::emit(core::Severity::Warning, "player", std::string(file) + " is no screensaver settings file: the defaults hold");
    return s;
}

bool write_settings(std::string_view file, const Settings& settings, std::string& error) {
    if (!platform::create_directories(platform::parent_path(file))) { error = "cannot make the folder of " + std::string(file); return false; }
    if (!platform::write_text(file, settings_json(settings))) { error = "cannot write " + std::string(file); return false; }
    return true;
}

std::vector<std::string> game_arguments(Mode mode, const Settings& settings, bool input) {
    std::vector<std::string> out{"--screensaver"};
    if (mode == Mode::Preview) out.emplace_back("--screensaver-preview");
    if (!settings.interaction || !input) out.emplace_back("--interaction=off");
    return out;
}

void apply(const Request& request, const Settings& settings, Options& options) {
    options.splash = SplashMode::Off;
    options.tier = settings.quality;
    if (!settings.sound || request.mode == Mode::Preview) options.audio_device = "none";
    if (request.host != nullptr) options.host_window = request.host;
    else if (request.mode == Mode::Full) options.cover_displays = true;
    options.cap_over_vsync = request.mode == Mode::Full || request.mode == Mode::Preview;
}

bool paced_by_display(const Options& options, std::uint32_t window) {
    if (window == 0 || options.cap_over_vsync) return false;
    return platform::target_frame_rate() <= 0 || platform::display_paces(window);
}

std::vector<std::string> application_arguments(std::span<const std::string_view> args) {
    std::vector<std::string> words(args.begin(), args.end());
    if (std::find(words.begin() + (words.empty() ? 0 : 1), words.end(), "--") == words.end()) words.emplace_back("--");
    words.emplace_back("--screensaver-app");
    return words;
}

void mark_application(int argc, char** argv) {
    if (!platform::is_regular_file(platform::join(build::player_layout_directory(platform::executable_directory()), build::kScreensaverMarker))) return;
    std::vector<std::string_view> args;
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    platform::set_process_arguments(application_arguments(args));
}

bool start(int argc, char** argv, Request& request, Settings& settings, int& exit_code) {
    request = Request{};
    exit_code = 0;
    const std::string exe = platform::executable_path();
    // a saver bundle's view: the system's host ends the run on any input, so the game runs on its own
    if (g_hosted.mode != Mode::None) {
        request = std::exchange(g_hosted, Request{});
        settings = read_settings(settings_file(saver_name(exe)));
        std::vector<std::string> words{exe, "--"};
        for (std::string& a : game_arguments(request.mode, settings, false)) words.push_back(std::move(a));
        platform::set_process_arguments(std::move(words));
        return false;
    }
    if (!screensaver_executable(exe)) return false;
    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    // player options (a script, a frame count) make a plain run of the same program
    if (!args.empty() && args[0].starts_with("--")) return false;
    std::string error;
    if (!parse_arguments(args, request, error)) {
        exit_code = fatal_exit("the screensaver did not start", error, 2, true);
        return true;
    }
    const std::string name = saver_name(exe);
    const std::string file = settings_file(name);
    settings = read_settings(file);
    if (request.mode == Mode::Password) return true;
    if (request.mode == Mode::Settings) {
        if (settings_dialog(name, settings, request.host) && !write_settings(file, settings, error)) exit_code = fatal_exit("the screensaver's settings were not saved", error, 2, true);
        return true;
    }
    std::vector<std::string> words{exe};
    for (const std::string_view a : args) words.emplace_back(a);
    words.emplace_back("--");
    for (std::string& a : game_arguments(request.mode, settings, true)) words.push_back(std::move(a));
    platform::set_process_arguments(std::move(words));
    return false;
}

#if !defined(_WIN32)
bool settings_dialog(std::string_view, Settings&, void*) {
    core::emit(core::Severity::Info, "player", "this platform's screensaver settings are its host's sheet: there is no dialog of the player");
    return false;
}
#endif

}  // namespace jage::player::screensaver
