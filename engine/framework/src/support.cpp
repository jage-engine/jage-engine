#include "jage/framework/privacy.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "privacy_internal.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/log_file.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/fatal.hpp"
#include "jage/player/player.hpp"
#include "jage/player/reports.hpp"

namespace jage::framework {
using namespace jage;
namespace json = core::json;

std::string utc(bool file) {
    char text[21]{};
    platform::format_utc(platform::wall_ns(), text);
    std::string result(text);
    if (file) {
        std::erase(result, '-');
        std::erase(result, ':');
        std::replace(result.begin(), result.end(), 'T', '-');
    }
    return result;
}

namespace {

std::string cleaned_log(const std::string& path, const telemetry::KnownVersions& known) {
    platform::MappedFile file;
    if (!platform::is_regular_file(path) || !file.open(path) || file.bytes().empty()) return {};
    std::string_view text(reinterpret_cast<const char*>(file.bytes().data()), file.bytes().size());
    std::string out;
    constexpr std::size_t limit = 8 << 20;
    if (text.size() > limit) {
        const auto start = text.find('\n', text.size() - limit - 1);
        const auto skip = start == text.npos ? text.size() : start + 1;
        text.remove_prefix(skip);
        out = "Omitted the first " + std::to_string(skip) + " bytes.\n";
    }
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        if (!line.empty()) out += telemetry::scrub(line, known);
        out += '\n';
        if (end == text.npos) break;
        text.remove_prefix(end + 1);
    }
    return out;
}

void add(std::vector<build::ZipEntry>& entries, const char* name, const std::string& text) {
    if (!text.empty()) entries.push_back({name, {text.begin(), text.end()}, true});
}

bool safe_name(std::string_view key) {
    return !key.empty() && key.size() <= 64 && key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") == key.npos;
}

std::string settings_text(std::string_view text) {
    json::Value settings;
    json::ParseError error;
    if (text.size() > 32768 || !json::parse(text, settings, error) || settings.type() != json::Type::Object) return {};
    json::Value result(json::Object{});
    for (const auto& [key, value] : settings.as_object())
        if (safe_name(key) && (value.is_number() || value.type() == json::Type::Bool)) result.set(key, value);
    return json::write_line(result);
}

std::string saves_text(std::string_view text) {
    json::Value saves;
    json::ParseError error;
    if (text.size() > 32768 || !json::parse(text, saves, error) || saves.type() != json::Type::Array) return {};
    json::Array slots;
    for (const auto& item : saves.as_array()) {
        json::Value slot(json::Object{});
        for (auto key : {"index", "kind", "savedUtc", "playtime", "titleLength", "detailLength", "compatible", "backup"})
            if (const auto* v = item.find(key); v && (v->is_number() || v->type() == json::Type::Bool)) slot.set(key, *v);
        const auto* saved = slot.find("savedUtc");
        if (saved && saved->type() == json::Type::Int) slots.push_back(std::move(slot));
    }
    const auto count = slots.size();
    std::stable_sort(slots.begin(), slots.end(), [](const auto& a, const auto& b) {
        return a.find("savedUtc")->as_int() > b.find("savedUtc")->as_int();
    });
    if (slots.size() > 10) slots.resize(10);
    return json::write_line(json::Object{{"count", static_cast<int>(count)}, {"slots", std::move(slots)}});
}

bool support_probe() {
    constexpr auto data = R"([{"savedUtc":3},{"savedUtc":4.5},{"savedUtc":true},{"savedUtc":8}])";
    json::Value result;
    json::ParseError error;
    if (!json::parse(saves_text(data), result, error)) return false;
    const auto& slots = result.find("slots")->as_array();
    return result.find("count")->as_int() == 2 && slots.size() == 2 &&
        slots[0].find("savedUtc")->as_int() == 8 && slots[1].find("savedUtc")->as_int() == 3;
}

JAGE_TEST_SCENE_PROBE("bundle-metadata", "framework", &support_probe);

int command(std::span<const std::string_view> args) {
    Bundle options;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        if (i + 1 == args.size()) return 2;
        if (args[i] == "--log") options.log = platform::absolute_path(args[i + 1]);
        else if (args[i] == "--out") options.output = platform::absolute_path(args[i + 1]);
        else return 2;
    }
    if (options.log.empty() || options.output.empty()) return 2;
    auto zip = support_bundle(options);
    if (zip.empty()) {
        core::emit(core::Severity::Error, "support", "use a regular player.log and a writable output folder");
        return 1;
    }
    std::puts(json::write_line(json::Object{{"path", zip}}).c_str());
    return 0;
}

}  // namespace

bool player_log_available() {
    const auto os = core::build_platform();
    return (os.starts_with("macos-") || os.starts_with("windows-") || os.starts_with("linux-")) &&
        platform::is_regular_file(player::log_path());
}

std::string support_bundle(const Bundle& options) {
    JAGE_PROFILE_ZONE("framework.support", "framework");
    const auto log = options.log.empty() ? player::log_path() : options.log;
    platform::finish_logs();  // this run's own lines up to here
    const std::string folder(platform::parent_path(log));
    if (platform::join(folder, "player.log") != log || !platform::is_regular_file(log)) return {};
    std::vector<build::ZipEntry> entries;
    const auto fn = player::privacy_hooks().command;
    const std::string game = fn ? fn("gameVersion", {}) : "", system = platform::os_version();
    const telemetry::KnownVersions known{core::version_string(), system, game};
    add(entries, "Player.log", cleaned_log(log, known));
    add(entries, "Player-prev.log", cleaned_log(platform::join(folder, "player-prev.log"), known));
    // the newest crash report beside the log: it holds nothing of the person or the game's own (manual 04, "Crash reports")
    std::string crash, crash_name;
    for (const std::string& path : platform::crash_reports(platform::join(folder, "crashes"))) {
        platform::CrashReport report;
        if (!platform::read_crash_report(path, report) || !platform::read_text(path, crash)) continue;
        crash_name = platform::file_name(path);
        add(entries, "crash-report.txt", crash);
        break;
    }
    const auto product = platform::application_name();
    add(entries, "support-info.json", json::write_line(json::Object{
        {"createdUtc", utc()}, {"product", telemetry::scrub(product)}, {"frameworkVersion", core::version_string()},
        {"gameVersion", game}, {"development", platform::development_app()},
        {"processor", telemetry::scrub(platform::processor_name())}, {"model", telemetry::scrub(platform::device_model())},
        {"crashReport", crash_name}, {"build", core::game_identity().build}, {"platform", core::build_platform()}, {"os", system},
        {"memoryMiB", platform::physical_memory_bytes() >> 20}, {"threads", static_cast<int>(platform::hardware_threads())},
        {"log", telemetry::scrub(log)}, {"previousLog", telemetry::scrub(platform::join(folder, "player-prev.log"))}, {"data", telemetry::scrub(platform::persistent_data_path())}}));
    if (!options.settings.empty()) add(entries, "settings.json", settings_text(options.settings));
    if (!options.saves.empty()) add(entries, "saves.json", saves_text(options.saves));
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!build::write_zip(entries, bytes, error)) return {};
    const auto stem = (safe_name(product) ? product : std::string("jage")) + "-support-" + utc(true);
    std::vector<std::string> folders;
    std::string home;
    if (!options.output.empty()) folders.push_back(options.output);
    else {
        if ((platform::get_env("USERPROFILE", home) || platform::get_env("HOME", home)) && !home.empty()) {
            folders.push_back(platform::join(home, "Desktop"));
            folders.push_back(platform::join(home, "Documents"));
            folders.push_back(home);
        }
        folders.push_back(folder);
    }
    for (const auto& target : folders) {
        if (platform::is_link(target)) continue;
        for (int i = 0; i < 100; ++i) {
            const auto path = platform::join(target, stem + (i ? "-" + std::to_string(i) : "") + ".zip");
            bool exists = false;
            if (platform::create_exclusive(path, bytes, &exists)) return path;
            if (!exists) break;
        }
    }
    return {};
}

std::string support_action(std::string_view op, std::string_view data) {
    if (!player_log_available()) return {};
    if (op == "log") return player::log_path();
    if (op == "copy") {
        platform::set_clipboard_text(player::log_path());
        std::string copy;
        return platform::clipboard_text(copy) && copy == player::log_path() ? "ok" : "";
    }
    if (op == "open") {
        std::string error;
        return platform::reveal_in_file_manager(player::log_path(), error) ? "ok" : "";
    }
    if (op == "bundle") {
        const auto pos = data.find('\n');
        if (pos != data.npos) return support_bundle({{}, {}, std::string(data.substr(0, pos)), std::string(data.substr(pos + 1))});
    }
    return {};
}

JAGE_COMMAND("support", "framework", "write a redacted local player support ZIP without sending it",
             "--log <player.log> --out <directory>", &command, None,
             {.paths = "log out"});

}  // namespace jage::framework
