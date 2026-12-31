#include "jage/player/fatal.hpp"

#include <vector>
#include "jage/core/recent_lines.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include <cstring>
#include <mutex>
#include <utility>

#include "jage/platform/application.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/player.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::player {
namespace {

struct Message {
    std::string_view kind;
    int code;
    std::string_view id, english, german;
};

constexpr Message messages[] = {
    {"relaunch", 0, "", "", ""},
    {"other", 1, "SF-XX-1", "Restart the game. If this happens again, contact support.", "Starte das Spiel neu. Wenn das wieder passiert, wende dich an den Support."},
    {"steam-1", 10, "SF-PI-1", "Start Steam and the game as the same user.", "Starte Steam und das Spiel mit demselben Benutzerkonto."},
    {"steam-2", 10, "SF-PI-2", "Start Steam, sign in and open the game from your library.", "Starte Steam, melde dich an und öffne das Spiel in deiner Bibliothek."},
    {"steam-3", 10, "SF-PI-3", "Update Steam and restart it.", "Aktualisiere Steam und starte es neu."},
    {"steam-9", 10, "SF-PI-9", "The Steam library is missing. Verify the game files.", "Die Steam-Bibliothek fehlt. Überprüfe die Spieldateien."},
    {"platforminit", 10, "SF-PI-20", "Restart the platform client and sign in.", "Starte den Client neu und melde dich an."},
    {"entitlement", 11, "SF-EN-1", "Sign in with the account that owns the game.", "Melde dich mit dem Konto an, dem das Spiel gehört."},
    {"steam-not-installed", 12, "SF-RL-1", "Install Steam before starting the game.", "Installiere Steam, bevor du das Spiel startest."},
    {"relaunchfailed", 12, "SF-RL-2", "Restart Steam and launch from your library.", "Starte Steam neu und öffne das Spiel in deiner Bibliothek."},
    {"requirements", 20, "SF-RQ-1", "Check the graphics requirements and update your driver.", "Prüfe die Grafikanforderungen und aktualisiere deinen Treiber."},
    {"content", 30, "SF-CT-1", "Verify or reinstall the game files.", "Überprüfe die Spieldateien oder installiere das Spiel neu."},
    {"storage", 40, "SF-ST-1", "Check free space and write access to your save folder.", "Prüfe den freien Speicher und die Schreibrechte für deine Spielstände."},
    {"refused", 50, "SF-RF-1", "Check the launch options and try again.", "Prüfe die Startoptionen und versuche es erneut."},
    {"watchdog", 60, "SF-WD-1", "The game stopped responding. Restart it.", "Das Spiel reagiert nicht mehr. Starte es neu."},
    {"unexpected", 70, "SF-UX-1", "An unexpected error occurred. Restart and contact support if it repeats.", "Ein unerwarteter Fehler ist aufgetreten. Starte neu und wende dich bei Wiederholung an den Support."},
};

std::mutex gate;
FatalError pending;
bool requested = false, explained = false;
std::string notice, crash;
std::vector<std::string> notice_reports;
char session_state = 0;

std::int32_t fatal(const char* kind, std::uint32_t n) {
    return kind && n && n <= 4096 && request_fatal({kind, n}) ? 1 : 0;
}

std::uint32_t privacy(const char* operation, const char* data, std::uint32_t n, char* out, std::uint32_t size) {
    if (!operation || (!data && n) || n > 65536 || !out || !size) return 0;
    std::string result;
    const std::string_view op(operation);
    if (op == "previous") result = previous_notice();
    else if (op == "crash") result = previous_crash();
    else if (op == "dismiss") {  // the game showed it on a screen of its own
        dismiss_previous();
        previous_notice_seen();
    }
    else if (op == "session") {
        const std::lock_guard lock(gate);
        if (session_state) result = session_state;
    }
    else if (const auto fn = privacy_hooks().command) result = fn(op, {data ? data : "", n});
    if (result.size() > size) return 0;
    std::memcpy(out, result.data(), result.size());
    return static_cast<std::uint32_t>(result.size());
}

void provide(JageApi& api) {
    api.fatal_exit = &fatal;
    api.player_privacy = &privacy;
}
[[maybe_unused]] const bool installed = (scripting::provide(&provide), true);

}  // namespace

PrivacyHooks& privacy_hooks() {
    static PrivacyHooks hooks;
    return hooks;
}

FatalError describe_fatal(std::string_view kind) {
    const auto split = kind.find(':');
    std::string key(kind.substr(0, split));
    for (char& c : key) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    if (key == "gpu") key = "requirements";
    if (key == "not-owned") key = "entitlement";
    if (key == "relaunch-loop") key = "relaunchfailed";
    for (const auto& m : messages) {
        if (key != m.kind) continue;
        FatalError error{m.code, std::string(m.id), {}, split == kind.npos ? key : std::string(kind.substr(split + 1))};
        if (m.code == 0) return error;
        const auto game = platform::application_name();
        const auto path = log_path();
        const auto code = std::to_string(m.code);
        const bool start = m.code >= 10 && m.code <= 50 && m.code != 40;
        error.text = game + (start ? " cannot start. " : m.code == 40 ? " cannot save. " : " had to close. ") +
            std::string(m.english) + "\nError code " + error.id + " (" + code + "). Log: " + path + "\n\n" +
            game + (start ? " kann nicht starten. " : m.code == 40 ? " kann nicht speichern. " : " musste beendet werden. ") +
            std::string(m.german) + "\nFehlercode " + error.id + " (" + code + "). Protokoll: " + path;
        return error;
    }
    return {-1, {}, {}, {}};
}

bool request_fatal(std::string_view kind) {
    auto error = describe_fatal(kind);
    if (error.code < 0) return false;
    const std::lock_guard lock(gate);
    if (requested) return false;
    requested = true;
    pending = std::move(error);
    return true;
}

FatalError pending_fatal() {
    const std::lock_guard lock(gate);
    return requested ? pending : FatalError{-1, {}, {}, {}};
}

void reset_fatal() {
    const std::lock_guard lock(gate);
    requested = explained = false;
    pending = {};
    notice.clear();
    notice_reports.clear();
    crash.clear();
    session_state = 0;
}

void set_previous_notice(std::string text, bool ended, std::vector<std::string> reports) {
    const std::lock_guard lock(gate);
    session_state = ended ? '1' : '0';
    notice = std::move(text);
    notice_reports = std::move(reports);
}

void previous_notice_seen() {
    std::vector<std::string> reports;
    {
        const std::lock_guard lock(gate);
        reports.swap(notice_reports);
    }
    for (const std::string& path : reports)
        (void)platform::rename(path, path.substr(0, path.size() - platform::kCrashReportNew.size()) + std::string(platform::kCrashReportSeen));
}

std::string previous_notice() {
    const std::lock_guard lock(gate);
    return notice;
}
void set_previous_crash(std::string json) {
    const std::lock_guard lock(gate);
    crash = std::move(json);
}

std::string previous_crash() {
    const std::lock_guard lock(gate);
    return crash;
}

void dismiss_previous() {
    const std::lock_guard lock(gate);
    notice.clear();
}

void halt_on_mobile() {
#if defined(__ANDROID__) || (JAGE_OS_IOS && !JAGE_OS_CATALYST)
    if (!fatal_box_allowed(true)) return;
    std::vector<platform::Event> events;
    while (platform::has_display()) {
        events.clear();
        (void)platform::poll_events(events);
        for (const auto& event : events)
            if (event.type == platform::EventType::Quit || event.type == platform::EventType::WindowClose) return;
        platform::sleep_ns(16000000);
    }
#endif
}

bool fatal_was_explained() {
    const std::lock_guard lock(gate);
    return explained;
}

void explain(const FatalError& error, bool native) {
    {
        const std::lock_guard lock(gate);
        explained = true;
    }
    if (!error.code) {
        core::emit(core::Severity::Info, "player", "Relaunching through the platform, exit 0");
        return;
    }
    const core::GameLineScope own;  // the reason is the game's text
    core::emit(core::Severity::Error, "FatalExit", error.id + " exit " + std::to_string(error.code) + ": " + error.reason + "\n" + error.text);
    if (native && fatal_box_allowed(true)) {
        (void)platform::fatal_message_box(platform::application_name(), error.text);
        halt_on_mobile();
    }
}

}  // namespace jage::player
