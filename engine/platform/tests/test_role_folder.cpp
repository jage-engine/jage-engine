#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

namespace {

#if JAGE_OS_MACOS || defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
constexpr bool kRoleFolders = true;
#else
constexpr bool kRoleFolders = false;
#endif

// JAGE_USER_DATA_DIR and JAGE_USER_CACHE_DIR below a test folder for the test's life; the variables, the name, the role and the heir come back.
class DataRoot {
public:
    explicit DataRoot(std::string_view tag) : tmp_(tag, true), name_(p::application_name()) {
        had_data_ = p::get_env("JAGE_USER_DATA_DIR", saved_data_);
        had_cache_ = p::get_env("JAGE_USER_CACHE_DIR", saved_cache_);
        JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", root()) && p::create_directories(cache()) && p::set_env("JAGE_USER_CACHE_DIR", cache()));
    }
    ~DataRoot() {
        // a role change gives the claim up, so no lock stays open in the folder the test removes
        p::set_process_role(p::ProcessRole::Server);
        p::set_process_role(p::ProcessRole::Client);
        p::set_layout_heir(p::ProcessRole::Client);
        p::set_application_name(name_);
        JAGE_CHECK(had_data_ ? p::set_env("JAGE_USER_DATA_DIR", saved_data_) : p::unset_env("JAGE_USER_DATA_DIR"));
        JAGE_CHECK(had_cache_ ? p::set_env("JAGE_USER_CACHE_DIR", saved_cache_) : p::unset_env("JAGE_USER_CACHE_DIR"));
    }
    DataRoot(const DataRoot&) = delete;
    DataRoot& operator=(const DataRoot&) = delete;
    [[nodiscard]] std::string root() const { return p::normalize(tmp_.path()); }
    [[nodiscard]] std::string cache() const { return p::join(root(), "cache-root"); }

private:
    jage::test::TempDir tmp_;
    std::string name_, saved_data_, saved_cache_;
    bool had_data_ = false, had_cache_ = false;
};

std::string text_of(const std::string& path) {
    std::string text;
    return p::read_text(path, text) ? text : std::string("<missing>");
}

// The claim's diagnostics, the harness's sink back afterwards.
std::vector<std::string> claim_lines(std::string_view also, bool& claimed) {
    std::vector<std::string> lines;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::vector<std::string>*>(user)->emplace_back(d.message); }, &lines);
    claimed = p::claim_role_folder(also);
    jage::test::install_sink();
    return lines;
}

bool has_line(const std::vector<std::string>& lines, const std::string& line) { return std::find(lines.begin(), lines.end(), line) != lines.end(); }

}  // namespace

// JAGE_GAME_DATA_DIR moves a game's data and cache and leaves the engine's own folders with the user's.
JAGE_TEST(application, a_game_data_folder_moves_the_games_data_and_cache_and_not_the_engines) {
    const DataRoot data("game-data-root");
    const std::string game = p::join(data.root(), "game"), name = p::application_name();
    p::set_application_name("jage-role-test");
    JAGE_CHECK(p::set_env("JAGE_GAME_DATA_DIR", game) && p::game_data_root_override() == game);
    JAGE_CHECK(p::claim_role_folder() && p::persistent_data_path() == p::join(p::join(game, "data/jage-role-test"), p::role_folder()));
    JAGE_CHECK(p::temporary_cache_path() == p::join(p::join(game, "cache/jage-role-test"), p::role_folder()) && !p::exists(p::join(data.root(), "jage-role-test")));
    JAGE_CHECK(p::user_data_directory("jage") == p::join(data.root(), "jage"));
    p::set_application_name("jage");
    JAGE_CHECK(p::persistent_data_path().starts_with(p::join(data.root(), "jage")));
    JAGE_CHECK(p::set_env("JAGE_GAME_DATA_DIR", "relative") && p::game_data_root_override().empty());
    JAGE_CHECK(p::unset_env("JAGE_GAME_DATA_DIR"));
    p::set_application_name(name);
}

// Bug: one copy of the preferences lived as long as the process, so a second game read the first one's; and a tool's save beside the running game was lost.
// Bug: a save folder born while a runtime narrowed the process's mask stayed closed to its owner: no save, no setting and no log in it.
JAGE_TEST(application, a_save_folder_closed_to_its_owner_is_opened_again_at_the_next_start) {
#if defined(_WIN32)
    std::printf("skipped: Windows has no file mode mask\n");
#else
    if constexpr (!kRoleFolders) {
        std::printf("skipped: Android and iOS keep one folder per app, which the system makes\n");
        return;
    }
    const DataRoot data("closed-save-folder");
    const std::string base = p::join(data.root(), "jage-role-test"), own = p::join(base, "client");
    p::set_application_name("jage-role-test");
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(p::claim_role_folder() && p::write_text(p::join(own, "save.txt"), "kept"));
    p::set_application_name("jage");
    JAGE_CHECK(p::set_file_mode(own, 0600) && p::set_file_mode(base, 0600));
    p::set_application_name("jage-role-test");
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    for (const std::string& line : lines) std::printf("    %s\n", line.c_str());
    JAGE_CHECK(claimed && p::persistent_data_path() == own && (p::file_mode(base) & 0777u) == 0700u && (p::file_mode(own) & 0777u) == 0700u);
    JAGE_CHECK(lines.size() == 2 && lines[0].starts_with(base + " was closed") && lines[1].starts_with(own + " was closed"));
    JAGE_CHECK(text_of(p::join(own, "save.txt")) == "kept" && p::write_text(p::join(own, "next.txt"), "x"));
    // a folder its user made read-only stays read-only
    p::set_application_name("jage");
    JAGE_CHECK(p::set_file_mode(own, 0500));
    p::set_application_name("jage-role-test");
    const std::vector<std::string> locked = claim_lines({}, claimed);
    JAGE_CHECK((p::file_mode(own) & 0777u) == 0500u && std::none_of(locked.begin(), locked.end(), [](const std::string& l) { return l.find("was closed") != std::string::npos; }));
    JAGE_CHECK(p::set_file_mode(own, 0700));
#endif
}

JAGE_TEST(application, a_new_name_reads_its_own_preferences_and_a_tool_at_the_running_game_shares_them) {
    const DataRoot data("prefs-of-a-name");
    const auto of = [](std::string_view key) { return p::preference(key).value_or("none"); };
    p::set_application_name("jage-prefs-one");
    p::set_preference("slot", "one");
    JAGE_CHECK(p::save_preferences());
    p::set_application_name("jage-prefs-two");
    std::printf("    the second game reads: %s\n", of("slot").c_str());
    JAGE_CHECK(of("slot") == "none");
    p::set_preference("slot", "two");
    JAGE_CHECK(p::save_preferences());
    p::set_application_name("jage-prefs-one");
    JAGE_CHECK(of("slot") == "one");
    // the framework's settings store through with_preferences while the game holds its own copy of the file
    JAGE_CHECK(p::with_preferences("jage-prefs-one", [] { p::set_preference("settings/volume", "3"); return p::save_preferences() ? 1 : 0; }) == 1);
    p::set_preference("slot", "one again");
    JAGE_CHECK(p::save_preferences());
    p::set_application_name("jage-prefs-two");
    p::set_application_name("jage-prefs-one");
    std::printf("    after both saved: settings/volume %s, slot %s\n", of("settings/volume").c_str(), of("slot").c_str());
    JAGE_CHECK(of("settings/volume") == "3" && of("slot") == "one again");
    JAGE_CHECK(p::with_preferences("jage-prefs-two", [&] { return of("slot") == "two" ? 1 : 0; }) == 1);
}

JAGE_TEST(application, each_role_writes_its_own_folder_and_a_held_one_moves_a_second_process_to_the_next) {
    p::ProcessRole parsed = p::ProcessRole::Server;
    JAGE_CHECK(p::parse_process_role("host", parsed) && parsed == p::ProcessRole::Host && !p::parse_process_role("Client", parsed) && !p::parse_process_role("server-2", parsed));
    JAGE_CHECK(p::process_role_name(p::ProcessRole::Server) == "server");
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: no role folder\n");
        JAGE_CHECK(p::role_folder().empty() && p::claim_role_folder() && p::role_folder_in("/a/b") == "/a/b");
        return;
    }
    const DataRoot data("role-folders");
    const std::string base = p::join(data.root(), "jage-role-test");
    p::set_application_name("jage-role-test");
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(p::claim_role_folder() && p::role_folder() == "client" && p::persistent_data_path() == p::join(base, "client"));
    JAGE_CHECK(p::temporary_cache_path() == p::join(p::user_cache_directory("jage-role-test"), "client"));
    p::set_process_role(p::ProcessRole::Server);
    JAGE_CHECK(p::role_folder() == "server" && p::persistent_data_path() == p::join(base, "server"));
    // another process holds the server folder: this one takes server-2 and holds it until it claims again
    p::FileLock other;
    JAGE_CHECK(other.acquire(p::join(base, "server/jage-role.lock")));
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "server-2" && p::persistent_data_path() == p::join(base, "server-2"));
    JAGE_CHECK(lines.size() == 1 && lines[0] == "another server of jage-role-test holds " + p::join(base, "server") + ": this one writes " + p::join(base, "server-2"));
    p::FileLock third;
    bool busy = false;
    JAGE_CHECK(!third.acquire(p::join(base, "server-2/jage-role.lock"), &busy) && busy);
    other.release();
    JAGE_CHECK(p::role_folder() == "server-2" && p::claim_role_folder() && p::role_folder() == "server");
    p::set_process_role(p::ProcessRole::Host);
    JAGE_CHECK(p::claim_role_folder() && p::persistent_data_path() == p::join(base, "host"));
    // a tool reads the first client's folder; a new name gives the claim up
    JAGE_CHECK(p::role_data_directory("jage-role-test") == p::join(base, "client") && p::role_data_directory("jage-role-test", p::ProcessRole::Server) == p::join(base, "server"));
    p::set_application_name("jage-role-test-2");
    JAGE_CHECK(p::role_folder() == "host" && third.acquire(p::join(base, "host/jage-role.lock")));
    std::printf("    client, server, server-2 while server is held, host; tools read %s\n", p::role_data_directory("jage-role-test").c_str());
}

JAGE_TEST(application, the_first_client_takes_the_layout_before_role_folders_once_and_leaves_a_note) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-layout");
    const std::string base = p::join(data.root(), "jage-role-move"), logs = p::join(data.root(), "Logs/jage-role-move");
    const std::string cache = p::join(data.cache(), "jage-role-move"), own = p::join(base, "client");
    // client/ is a role folder an interrupted move left (its mark); server/ is the game's own folder of that name
    JAGE_CHECK(p::create_directories(p::join(base, "saves")) && p::create_directories(p::join(base, "annotations")) && p::create_directories(p::join(own, "saves")) &&
               p::create_directories(p::join(base, "server")) && p::create_directories(logs) && p::create_directories(cache));
    JAGE_CHECK(p::write_text(p::join(base, "preferences.json"), "{\"volume\":\"3\"}") && p::write_text(p::join(base, "saves/slot1.json"), "save") &&
               p::write_text(p::join(base, "saves/slot2.json"), "old2") && p::write_text(p::join(base, "player.log"), "old run") &&
               p::write_text(p::join(base, "jage-server-crash"), "record") && p::write_text(p::join(base, "annotations/note.json"), "note") &&
               p::write_text(p::join(base, "kept.txt"), "old") && p::write_text(p::join(base, "server/world.json"), "game") && p::write_text(p::join(own, "jage-role.lock"), "") &&
               p::write_text(p::join(own, "kept.txt"), "new") && p::write_text(p::join(own, "saves/slot2.json"), "new2") && p::write_text(p::join(logs, "player.log"), "logged") &&
               p::write_text(p::join(cache, "shaders.bin"), "cached"));
    p::set_application_name("jage-role-move");
    p::set_process_role(p::ProcessRole::Client);
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines(logs, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "client");
    JAGE_CHECK(text_of(p::join(own, "preferences.json")) == "{\"volume\":\"3\"}" && text_of(p::join(own, "saves/slot1.json")) == "save" &&
               text_of(p::join(own, "player.log")) == "old run" && text_of(p::join(base, "server/jage-server-crash")) == "record" &&
               text_of(p::join(own, "server/world.json")) == "game" && p::exists(p::join(base, "server/jage-role.lock")));
    JAGE_CHECK(!p::exists(p::join(base, "preferences.json")) && !p::exists(p::join(base, "saves/slot1.json")) && !p::exists(p::join(base, "jage-server-crash")));
    JAGE_CHECK(text_of(p::join(base, "annotations/note.json")) == "note" && text_of(p::join(base, "kept.txt")) == "old" && text_of(p::join(own, "kept.txt")) == "new" &&
               text_of(p::join(base, "saves/slot2.json")) == "old2" && text_of(p::join(own, "saves/slot2.json")) == "new2");
    JAGE_CHECK(text_of(p::join(logs, "client/player.log")) == "logged" && !p::exists(p::join(logs, "player.log")) && text_of(p::join(cache, "client/shaders.bin")) == "cached");
    JAGE_CHECK(text_of(p::join(base, "jage-layout")) == "2\n" && text_of(p::join(logs, "jage-layout")) == "2\n" && text_of(p::join(base, "jage-moved.txt")).find(own) != std::string::npos &&
               text_of(p::join(base, "jage-moved.txt")).find("delete " + p::join(base, "jage-layout")) != std::string::npos);
    JAGE_CHECK(lines.size() == 5 && has_line(lines, p::join(base, "kept.txt") + " from before role folders stays where it is: " + p::join(own, "kept.txt") + " is there already") &&
               has_line(lines, p::join(base, "saves/slot2.json") + " from before role folders stays where it is: " + p::join(own, "saves/slot2.json") + " is there already"));
    JAGE_CHECK(lines.size() == 5 && lines[2] == "moved 5 entries of " + base + " from before role folders into " + own &&
               lines[3] == "moved 1 entry of " + logs + " from before role folders into " + p::join(logs, "client") &&
               lines[4] == "moved 1 entry of " + cache + " from before role folders into " + p::join(cache, "client"));
    // an older build ran in between: the move ran once and leaves what it wrote
    JAGE_CHECK(p::write_text(p::join(base, "preferences.json"), "older"));
    p::set_process_role(p::ProcessRole::Server);
    p::set_process_role(p::ProcessRole::Client);
    const std::vector<std::string> again = claim_lines(logs, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "client" && again.empty() && text_of(p::join(base, "preferences.json")) == "older" &&
               text_of(p::join(own, "preferences.json")) == "{\"volume\":\"3\"}");
    // a second client takes client-2
    p::FileLock first;
    JAGE_CHECK(!first.acquire(p::join(own, "jage-role.lock")));
    p::set_process_role(p::ProcessRole::Server);
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(first.acquire(p::join(own, "jage-role.lock")));
    const std::vector<std::string> second = claim_lines({}, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "client-2" && second.size() == 1);
    // the engine's own folders keep their layout
    JAGE_CHECK(p::create_directories(p::join(data.root(), "jage/installs")) && p::write_text(p::join(data.root(), "jage/installs/state.json"), "{}"));
    p::set_application_name("jage");
    JAGE_CHECK(p::claim_role_folder() && text_of(p::join(data.root(), "jage/installs/state.json")) == "{}" && !p::exists(p::join(data.root(), "jage/client/installs")));
    std::printf("    client took preferences, saves, the log, the cache and the game's server folder once; kept.txt, saves/slot2.json, annotations stayed\n");
}

JAGE_TEST(application, a_claim_without_a_product_keeps_its_files_in_the_engines_folder) {
    const DataRoot data("role-engine-name");
    p::set_application_name("");
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(p::claim_role_folder());
    const std::string saves = p::persistent_data_path();
    JAGE_CHECK(p::write_text(p::join(saves, "preferences.json"), "{}") && saves.starts_with(p::join(data.root(), p::kEngineFolder)));
}

JAGE_TEST(application, a_server_that_starts_first_takes_only_crash_records_and_a_server_build_takes_all) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-heir");
    const std::string base = p::join(data.root(), "jage-role-heir");
    JAGE_CHECK(p::create_directories(p::join(base, "saves")) && p::write_text(p::join(base, "preferences.json"), "prefs") &&
               p::write_text(p::join(base, "saves/slot1.json"), "save") && p::write_text(p::join(base, "jage-server-crash"), "record"));
    p::set_application_name("jage-role-heir");
    p::set_process_role(p::ProcessRole::Server);
    bool claimed = false;
    const std::vector<std::string> server = claim_lines({}, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "server" && text_of(p::join(base, "server/jage-server-crash")) == "record" && text_of(p::join(base, "preferences.json")) == "prefs" &&
               !p::exists(p::join(base, "server/preferences.json")) && !p::exists(p::join(base, "jage-layout")));
    JAGE_CHECK(server.size() == 1 && server[0] == "moved 1 entry of " + base + " from before role folders into " + p::join(base, "server"));
    p::set_process_role(p::ProcessRole::Client);
    const std::vector<std::string> client = claim_lines({}, claimed);
    JAGE_CHECK(claimed && text_of(p::join(base, "client/preferences.json")) == "prefs" && text_of(p::join(base, "client/saves/slot1.json")) == "save" &&
               client.size() == 1 && client[0] == "moved 2 entries of " + base + " from before role folders into " + p::join(base, "client"));
    // a server build's data was the server's
    const std::string built = p::join(data.root(), "jage-role-built");
    JAGE_CHECK(p::create_directories(built) && p::write_text(p::join(built, "world.json"), "zone"));
    p::set_application_name("jage-role-built");
    p::set_process_role(p::ProcessRole::Server);
    p::set_layout_heir(p::ProcessRole::Server);
    JAGE_CHECK(p::claim_role_folder() && text_of(p::join(built, "server/world.json")) == "zone" && text_of(p::join(built, "jage-layout")) == "2\n");
    std::printf("    the server moved the crash record only, the client the saves; a server build took the server's world\n");
}

JAGE_TEST(application, a_claim_waits_for_the_move_another_process_runs) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-wait");
    const std::string base = p::join(data.root(), "jage-role-wait");
    JAGE_CHECK(p::create_directories(base) && p::write_text(p::join(base, "preferences.json"), "prefs"));
    p::FileLock other;
    JAGE_CHECK(other.acquire(p::join(base, ".jage-role-migration.lock")));
    const std::int64_t start = p::monotonic_ns();
    jage::test::Thread done([&] {
        p::sleep_ns(300'000'000);
        other.release();
    });
    p::set_application_name("jage-role-wait");
    p::set_process_role(p::ProcessRole::Client);
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    const double waited_ms = static_cast<double>(p::monotonic_ns() - start) / 1e6;
    done.join();
    JAGE_CHECK(claimed && text_of(p::join(base, "client/preferences.json")) == "prefs" && waited_ms >= 250.0);
    JAGE_CHECK(lines.size() == 1 && lines[0] == "moved 1 entry of " + base + " from before role folders into " + p::join(base, "client"));
    std::printf("    the claim waited %.0f ms for the other process's move, then moved preferences.json\n", waited_ms);
}

JAGE_TEST(application, an_entry_that_cannot_move_keeps_the_move_open_for_the_next_start) {
#if defined(_WIN32)
    std::printf("    a folder's mode is POSIX: Windows denies through its access list\n");
#else
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    if (::geteuid() == 0) {
        std::printf("    root writes into a folder without write permission: skipped\n");
        return;
    }
    const DataRoot data("role-retry");
    const std::string base = p::join(data.root(), "jage-role-retry"), own = p::join(base, "client");
    JAGE_CHECK(p::create_directories(p::join(base, "saves")) && p::create_directories(own) && p::write_text(p::join(base, "saves/slot1.json"), "save") &&
               p::write_text(p::join(own, "jage-role.lock"), "") && ::chmod(own.c_str(), 0555) == 0);
    p::set_application_name("jage-role-retry");
    p::set_process_role(p::ProcessRole::Client);
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "client" && text_of(p::join(base, "saves/slot1.json")) == "save" && !p::exists(p::join(base, "jage-layout")));
    JAGE_CHECK(has_line(lines, "1 entry of " + base + " did not move: the next start tries again"));
    JAGE_CHECK(::chmod(own.c_str(), 0755) == 0);
    p::set_process_role(p::ProcessRole::Server);
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(p::claim_role_folder() && text_of(p::join(own, "saves/slot1.json")) == "save" && text_of(p::join(base, "jage-layout")) == "2\n");
    std::printf("    saves/ stayed while client/ took no entry and no mark was written; the next claim moved it\n");
#endif
}

JAGE_TEST(application, files_put_back_beside_an_empty_client_folder_are_named_at_the_next_start) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-back");
    const std::string base = p::join(data.root(), "jage-role-back"), own = p::join(base, "client");
    JAGE_CHECK(p::create_directories(base) && p::write_text(p::join(base, "preferences.json"), "prefs"));
    p::set_application_name("jage-role-back");
    p::set_process_role(p::ProcessRole::Client);
    JAGE_CHECK(p::claim_role_folder() && text_of(p::join(own, "preferences.json")) == "prefs");
    // the player followed jage-moved.txt for an older build and kept jage-layout
    JAGE_CHECK(p::rename_new(p::join(own, "preferences.json"), p::join(base, "preferences.json")));
    p::set_process_role(p::ProcessRole::Server);
    p::set_process_role(p::ProcessRole::Client);
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    JAGE_CHECK(claimed && text_of(p::join(base, "preferences.json")) == "prefs" &&
               has_line(lines, base + " holds files beside an empty " + own + ": move them into it, or delete " + p::join(base, "jage-layout") + " and the next start moves them"));
    std::printf("    preferences.json put back beside an empty client folder is named in a Warning\n");
}

JAGE_TEST(application, a_tool_before_the_first_claim_reads_and_writes_the_layout_the_claim_moves) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-tool");
    const std::string base = p::join(data.root(), "jage-role-tool"), own = p::join(base, "client");
    JAGE_CHECK(p::create_directories(base) && p::write_text(p::join(base, "preferences.json"), "old"));
    p::set_application_name("jage-role-tool");
    p::set_process_role(p::ProcessRole::Client);
    const std::string tool = p::role_data_directory("jage-role-tool");
    JAGE_CHECK(tool == base && p::persistent_data_path() == base && !p::exists(own) && p::write_text(p::join(tool, "graphics.json"), "tool"));
    JAGE_CHECK(p::claim_role_folder() && text_of(p::join(own, "preferences.json")) == "old" && text_of(p::join(own, "graphics.json")) == "tool" &&
               p::role_data_directory("jage-role-tool") == own && p::persistent_data_path() == own);
    std::printf("    before the first claim the tool read and wrote %s; the claim moved both files into client\n", tool.c_str());
}

JAGE_TEST(application, a_game_folder_named_client_that_cannot_move_aside_stays_the_first_clients) {
    if constexpr (!kRoleFolders) {
        std::printf("    Android and iOS keep one folder per app: nothing moves\n");
        return;
    }
    const DataRoot data("role-aside");
    const std::string base = p::join(data.root(), "jage-role-aside"), own = p::join(base, "client");
    JAGE_CHECK(p::create_directories(own) && p::create_directories(p::join(base, "client.jage-moving")) && p::write_text(p::join(own, "own.txt"), "game") &&
               p::write_text(p::join(base, "preferences.json"), "prefs"));
    p::set_application_name("jage-role-aside");
    p::set_process_role(p::ProcessRole::Client);
    bool claimed = false;
    const std::vector<std::string> lines = claim_lines({}, claimed);
    JAGE_CHECK(claimed && p::role_folder() == "client" && text_of(p::join(own, "own.txt")) == "game" && text_of(p::join(own, "preferences.json")) == "prefs");
    JAGE_CHECK(has_line(lines, own + " holds no role folder and could not move aside: the first client takes it with what it holds"));
    std::printf("    client/ of the game stayed in place and became the first client's folder\n");
}

#if defined(_WIN32)
JAGE_TEST(application, a_reader_that_opens_a_new_claim_lock_a_moment_leaves_the_folder_to_its_process) {
    const DataRoot data("role-scan");
    const std::string base = p::join(data.root(), "jage-role-scan");
    JAGE_CHECK(p::create_directories(p::join(base, "client")) && p::write_text(p::join(base, "client/jage-role.lock"), ""));
    const std::string path = p::join(base, "client/jage-role.lock");
    std::wstring lock_path(static_cast<std::size_t>(::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0)), L'\0');
    JAGE_CHECK(!lock_path.empty() && ::MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, lock_path.data(), static_cast<int>(lock_path.size())) > 0);
    // a scanner's read without sharing write: the claim's open for writing meets a sharing violation until it closes
    HANDLE scan = ::CreateFileW(lock_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    JAGE_CHECK(scan != INVALID_HANDLE_VALUE);
    jage::test::Thread done([&] {
        p::sleep_ns(100'000'000);
        ::CloseHandle(scan);
    });
    p::set_application_name("jage-role-scan");
    p::set_process_role(p::ProcessRole::Client);
    const bool claimed = p::claim_role_folder();
    done.join();
    JAGE_CHECK(claimed && p::role_folder() == "client");
    std::printf("    a 100 ms read of client/jage-role.lock left the folder to this client\n");
}
#endif
