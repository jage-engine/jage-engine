// The confinement of an MCP call (manual 04, "Files under a confinement"): the files, threads, programs and libraries it reaches.
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/apple_system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

namespace {
struct Folders {
    jage::test::TempDir in{"confine-in"}, read{"confine-read"}, out{"confine-out"};
    std::string secret = out.child("secret.txt"), text;
    Folders() { JAGE_CHECK(p::write_text(secret, "s") && p::write_text(read.child("r.txt"), "r") && p::write_text(in.child("i.txt"), "i")); }
    [[nodiscard]] p::Confinement given() const {
        p::Confinement c;
        c.folders = {in.path()};
        c.read = {read.path()};
        return c;
    }
    [[nodiscard]] bool reads_outside() { return p::read_text(secret, text); }
};
struct Ask {
    Folders* folders = nullptr;
    bool read = false;
};
void ask(void* arg) {
    auto& a = *static_cast<Ask*>(arg);
    std::string text;
    a.read = p::read_text(a.folders->secret, text);
}
bool thread_reads_outside(p::ThreadKind kind, Folders& f) {
    Ask a{&f};
    p::ThreadHandle t;
    JAGE_CHECK(p::start_thread_with_stack(kind, p::kJobWorkerStackBytes, &ask, &a, t));
    p::join_thread(t);
    return a.read;
}
}  // namespace

JAGE_TEST(confine, a_call_reaches_its_folders_and_none_beside_them) {
    Folders f;
    std::vector<std::string> warnings;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &warnings);
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(p::read_text(f.in.child("i.txt"), f.text) && p::write_text(f.in.child("sub.txt"), "x") && p::read_text(f.read.child("r.txt"), f.text));
        JAGE_CHECK(warnings.empty());
        JAGE_CHECK(!p::write_text(f.read.child("w.txt"), "x") && p::refused_by_confinement());
        JAGE_CHECK(f.reads_outside() || p::read_failure(f.out.child("secret.txt")).starts_with("it lies outside the folders"));
        JAGE_CHECK(!f.reads_outside() && !p::exists(f.secret) && !p::write_text(f.out.child("w.txt"), "x") && !p::remove_file(f.secret));
        std::vector<p::FileInfo> entries;
        JAGE_CHECK(!p::list_directory(f.out.path(), entries) && entries.empty());
        JAGE_CHECK(!p::copy_file(f.secret, f.in.child("copy.txt")) && !p::rename(f.in.child("i.txt"), f.out.child("i.txt")));
        JAGE_CHECK(!p::read_text(p::join(f.in.path(), "../" + std::string(p::file_name(f.out.path())) + "/secret.txt"), f.text));
    }
    // an existing and a missing file outside read alike
    const std::size_t before = warnings.size();
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(!p::read_text(f.secret, f.text) && !p::read_text(f.out.child("absent.txt"), f.text));
    }
    jage::test::install_sink();
    JAGE_CHECK(before > 0 && warnings.size() == before + 2);
    if (warnings.size() == before + 2) JAGE_CHECK(warnings[before] == "outside the folders this MCP server may use: " + f.secret && warnings[before + 1] == "outside the folders this MCP server may use: " + f.out.child("absent.txt"));
    JAGE_CHECK(f.reads_outside() && p::read_text(f.in.child("i.txt"), f.text) && !p::exists(f.out.child("w.txt")) && !p::exists(f.read.child("w.txt")));
}

#if defined(__APPLE__)
JAGE_TEST(confine, a_call_sets_the_backup_flag_only_in_its_folders) {
    Folders f;
    const std::string own = f.in.child("i.txt");
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(p::set_excluded_from_backup(own, true) && p::is_excluded_from_backup(own));
        JAGE_CHECK(!p::set_excluded_from_backup(f.secret, true) && p::refused_by_confinement());
    }
    JAGE_CHECK(p::is_excluded_from_backup(own) && !p::is_excluded_from_backup(f.secret));
}
#endif

// The parent of an allowed folder was refused, so a private folder was made in no folder a call may write.
JAGE_TEST(confine, a_private_folder_is_made_where_a_call_may_write) {
    Folders f;
    const p::ConfinementScope held(f.given());
    const auto fresh = f.in.child("work/code");
    JAGE_CHECK(p::create_new_private_directory(fresh) && p::is_owner_only(fresh));
    JAGE_CHECK(!p::create_new_private_directory(fresh) && p::is_directory(fresh));
    JAGE_CHECK(p::create_private_directories(f.in.path()) && p::create_private_directories(f.in.child("a/b")) && p::is_directory(f.in.child("a/b")));
    JAGE_CHECK(!p::create_private_directories(f.out.child("a")) && !p::create_private_directories(f.read.path()) && !p::read_text(f.secret, f.text));
    const p::EngineRootAccess own(p::EngineRoot::FeedMemory, f.out.child("home"));
    JAGE_CHECK(p::create_private_directories(f.out.child("home")) && !p::create_private_directories(f.out.child("a")));
}

// Bug: the engine's own access to a folder went on for the frames of a play that began under it, and a home of packages was readable with the user's lists in it.
JAGE_TEST(confine, an_access_of_the_engine_ends_at_the_play_and_a_home_keeps_its_named_files) {
    Folders f;
    const std::string home = f.out.child("home"), list = home + "/feeds.json", package = home + "/packages/feeds.json";
    JAGE_CHECK(p::create_directories(home + "/packages") && p::write_text(list, "feeds") && p::write_text(package, "package"));
    const p::ConfinementScope held(f.given());
    {
        const p::EngineRootAccess own(p::EngineRoot::FeedMemory, f.out.path());
        JAGE_CHECK(p::read_text(f.secret, f.text));
        {
            const p::CallMarksScope as_player(p::CallMarks::current().of_play());
            JAGE_CHECK(!p::read_text(f.secret, f.text));
        }
        JAGE_CHECK(p::read_text(f.secret, f.text));
    }
    JAGE_CHECK(!p::read_text(package, f.text));
    p::admit_engine_reads(home, {"feeds.json", "devices.json"});
    JAGE_CHECK(p::read_text(package, f.text) && f.text == "package" && !p::read_text(list, f.text) && !p::write_text(package, "x"));
    const p::EngineRootAccess reader(p::EngineRoot::FeedMemory, list, false);
    JAGE_CHECK(p::read_text(list, f.text) && f.text == "feeds" && !p::write_text(list, "x"));
}

#if !defined(_WIN32)
JAGE_TEST(confine, a_link_in_the_project_that_leads_out_is_refused_and_can_be_removed) {
    Folders f;
    JAGE_CHECK(p::create_symlink(f.secret, f.in.child("link")) && p::create_symlink(f.out.path(), f.in.child("folder")));
    const p::ConfinementScope held(f.given());
    JAGE_CHECK(!p::read_text(f.in.child("link"), f.text) && !p::read_text(f.in.child("folder/secret.txt"), f.text) && !p::write_text(f.in.child("folder/new.txt"), "x"));
    JAGE_CHECK(p::is_link(f.in.child("link")) && p::remove_file(f.in.child("link")));
}
#endif

JAGE_TEST(confine, a_work_thread_holds_the_confinement_it_started_in_and_a_service_thread_none) {
    Folders f;
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(!thread_reads_outside(p::ThreadKind::Work, f) && thread_reads_outside(p::ThreadKind::Service, f));
    }
    JAGE_CHECK(thread_reads_outside(p::ThreadKind::Work, f));
}

JAGE_TEST(confine, a_carried_request_and_the_state_of_a_call_keep_its_confinement) {
    Folders f;
    p::Carried<int> asked;
    p::CallMarks state;
    {
        const p::ConfinementScope held(f.given());
        asked = p::Carried<int>(1);
        state = p::CallMarks::current();
        const p::CallMarksScope users{p::CallMarks{}};
        JAGE_CHECK(f.reads_outside());
    }
    JAGE_CHECK(!asked.run([&](int) { return f.reads_outside(); }) && f.reads_outside());
    {
        const p::CallMarksScope frame(state);
        JAGE_CHECK(!f.reads_outside());
    }
    JAGE_CHECK(f.reads_outside());
}

JAGE_TEST(confine, an_engine_folder_is_reached_through_its_guard_only) {
    Folders f;
    const jage::test::TempDir user("confine-user");
    std::string was;
    const bool had = p::get_env("JAGE_USER_CACHE_DIR", was);
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", user.path()));
    const std::string cache = p::join(p::engine_cache_directory(), "derived");
    JAGE_CHECK(p::create_directories(cache) && p::write_text(p::join(cache, "b.bin"), "b"));
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(!p::read_text(p::join(cache, "b.bin"), f.text) && !p::write_text(p::join(cache, "c.bin"), "c"));
        {
            const p::EngineRootAccess own(p::EngineRoot::Derived, cache, p::EngineFolderOnly{});
            JAGE_CHECK(p::read_text(p::join(cache, "b.bin"), f.text) && p::write_text(p::join(cache, "c.bin"), "c") && !f.reads_outside());
            JAGE_CHECK(!thread_reads_outside(p::ThreadKind::Work, f));
        }
        {
            // a folder a document names is not the engine's, so the same guard opens nothing
            const p::EngineRootAccess named(p::EngineRoot::Derived, f.out.path(), p::EngineFolderOnly{});
            JAGE_CHECK(!f.reads_outside() && !p::write_text(f.out.child("w.txt"), "x"));
        }
        {
            const p::EngineRootAccess empty(p::EngineRoot::Toolchain, {}, false);
            JAGE_CHECK(!f.reads_outside());
            const p::EngineRootAccess look(p::EngineRoot::Toolchain, p::EveryFolder{});
            JAGE_CHECK(f.reads_outside() && !p::write_text(f.out.child("w.txt"), "x"));
        }
        JAGE_CHECK(!p::read_text(p::join(cache, "b.bin"), f.text));
        const p::ScopedTempDir scratch("confine-scratch");
        JAGE_CHECK(p::write_text(p::join(scratch.path(), "s.txt"), "s"));
    }
    JAGE_CHECK(had ? p::set_env("JAGE_USER_CACHE_DIR", was) : p::unset_env("JAGE_USER_CACHE_DIR"));
}

JAGE_TEST(confine, the_process_temp_folder_is_made_again_inside_a_call) {
    Folders f;
    const std::string dir = p::process_temp_directory();
    JAGE_CHECK(p::remove_directory(dir));
    const p::ConfinementScope held(f.given());
    JAGE_CHECK(p::process_temp_directory() == dir && p::process_temp_directory() == dir && p::is_directory(dir));
    JAGE_CHECK(p::write_text(p::join(dir, "a.txt"), "a") && !p::write_text(p::join(p::parent_path(dir), "beside.txt"), "b"));
}

JAGE_TEST(confine, a_program_starts_by_its_class) {
    Folders f;
    const std::string planted = f.in.child("tool");
    JAGE_CHECK(p::copy_file(p::executable_path(), planted));
    p::Confinement given = f.given();
    p::ProcessResult r;
    const std::string_view none[] = {"process-temp"};
    {
        const p::ConfinementScope held(given);
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), none, r) && r.exit_code == 0);
        JAGE_CHECK(!p::run_process(p::ProgramClass::Engine, planted, none, r) && !p::run_process(p::ProgramClass::Toolchain, planted, none, r));
    }
    given.no_code = true;
    const p::ConfinementScope closed(given);
    JAGE_CHECK(p::launch_detached(p::ProgramClass::Engine, p::executable_path(), none) == 0);
    JAGE_CHECK(!p::run_process(p::ProgramClass::ProjectCode, planted, none, r) && r.stderr_text.find("--no-code") != std::string::npos);
    JAGE_CHECK(!p::run_process(p::ProgramClass::ProjectBuild, p::executable_path(), none, r) && r.stderr_text.find("--no-code") != std::string::npos);
#if defined(_WIN32)
    JAGE_CHECK(p::write_text(f.in.child("tool.bat"), "@exit /b 0\r\n") && !p::run_process(p::ProgramClass::Toolchain, f.in.child("tool.bat"), {}, r));
#endif
}

JAGE_TEST(confine, a_git_child_gets_one_path_without_the_calls_folders_and_a_quiet_configuration) {
    Folders f;
    std::string path;
    JAGE_CHECK(p::get_env("PATH", path));
#if defined(_WIN32)
    const std::string separator = ";";
#else
    const std::string separator = ":";
#endif
    JAGE_CHECK(p::set_env("PATH", f.in.path() + separator + path));
    {
        const p::ConfinementScope held(f.given());
        const auto environment = p::git_reading_environment();
        bool confined = false;
        p::detail::ChildStart start;
        std::string error;
        JAGE_CHECK(p::detail::confine_child(p::ProgramClass::Engine, p::executable_path(), {}, environment, confined, start, error) && confined);
        int paths = 0, quiet = 0;
        for (const auto& [name, value] : start.environment) {
            if (name.size() == 4 && (name[0] | 32) == 'p' && (name[1] | 32) == 'a' && (name[2] | 32) == 't' && (name[3] | 32) == 'h') { ++paths; JAGE_CHECK(value.find(f.in.path()) == std::string::npos); }
            quiet += name.starts_with("GIT_CONFIG_KEY_") && (value == "core.fsmonitor" || value == "core.sshCommand" || value == "protocol.allow");
        }
        JAGE_CHECK(paths == 1 && quiet == 3);
    }
    for (const auto& [name, value] : p::git_reading_environment()) JAGE_CHECK(!name.starts_with("GIT_CONFIG_KEY_"));
    JAGE_CHECK(p::set_env("PATH", path));
}

JAGE_TEST(confine, no_code_loads_no_library_of_the_project) {
    Folders f;
    const std::string library = f.in.child("game.library");
    JAGE_CHECK(p::write_text(library, "no library"));
    p::Confinement given = f.given();
    given.no_code = true;
    const std::string here = p::current_directory();
    {
        const p::ConfinementScope held(given);
        p::Library l;
        std::string error;
        JAGE_CHECK(!l.open(library, error) && error.find("is project code; this MCP server was started with --no-code") != std::string::npos);
        // a bare name that the working folder holds is that file, any other the system's
        JAGE_CHECK(p::set_current_directory(f.in.path()));
        JAGE_CHECK(!l.open("game.library", error) && error.find("game.library is project code") == 0);
        JAGE_CHECK(!l.open("no-such.library", error) && error.find("--no-code") == std::string::npos);
    }
    JAGE_CHECK(p::set_current_directory(here));
}

// Bug: a link in the project, or a path in one of its documents, that ended in the game's folder was followed for every call, not only for the play.
JAGE_TEST(confine, a_link_in_the_project_into_the_games_folder_leads_the_play_alone_there) {
    const jage::test::TempDir project("confine-link-in"), game("confine-link-game");
    JAGE_CHECK(p::create_directories(p::join(game.path(), "saves")) && p::write_text(p::join(game.path(), "saves/slot.json"), "save"));
    if (!p::create_directory_link(p::join(game.path(), "saves"), p::join(project.path(), "scenes"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const p::ConfinementScope held({.folders = {project.path()}, .read = {}, .game = "Linked", .game_folders = {game.path()}});
    const std::string through = p::join(project.path(), "scenes/slot.json");
    std::string text;
    JAGE_CHECK(!p::read_text(through, text) && !p::write_text(through, "other"));
    const p::CallMarksScope as_player(p::CallMarks::current().of_play());
    JAGE_CHECK(p::read_text(through, text) && text == "save" && p::write_text(through, "played"));
}

// Bug: a product called as another program's folder in the user's data opened that folder.
JAGE_TEST(confine, a_folder_with_files_is_the_games_only_with_the_mark_of_a_start) {
    const jage::test::TempDir user("confine-mark");
    std::string data, cache;
    const bool had_data = p::get_env("JAGE_USER_DATA_DIR", data), had_cache = p::get_env("JAGE_USER_CACHE_DIR", cache);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", p::join(user.path(), "data")) && p::set_env("JAGE_USER_CACHE_DIR", p::join(user.path(), "cache")));
    const std::string name = "Another Program", own = p::join(user.path(), "data/" + name);
    p::Confinement given;
    JAGE_CHECK(p::create_directories(p::join(own, "empty")) && p::admit_game(name, given));
    JAGE_CHECK(p::create_directories(p::join(own, "Profile")) && p::write_text(p::join(own, "Profile/logins.db"), "secret") && !p::admit_game(name, given) && given.game_folders.empty());
#if JAGE_OS_MACOS || defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    std::string error;
    {
        const p::ConfinementScope held(given);
        JAGE_CHECK(p::confined_game_name(name, error).empty() && error.find("holds files that no start of this game wrote") != std::string::npos);
    }
    // Bug: `jage settings set` before the first start wrote into a folder no play of an MCP call was let into: a new folder gets the mark, one with files does not
    p::mark_new_game_folder(name);
    JAGE_CHECK(!p::admit_game(name, given));
    p::mark_new_game_folder("Set Before Its Start");
    const auto set = [] { p::set_preference("settings/game.fov", "85"); return p::save_preferences() ? 1 : 0; };
    JAGE_CHECK(p::with_preferences("Set Before Its Start", set) == 1 && p::admit_game("Set Before Its Start", given) && !given.game_folders.empty());
    // the person plays the project once: the folder is the game's from then on
    const std::string was = p::application_name();
    p::set_application_name(name);
    p::mark_game_folder();
    p::set_application_name(was);
    JAGE_CHECK(p::exists(p::join(own, "client/jage-role.lock")) && p::admit_game(name, given) && !given.game_folders.empty());
#endif
    JAGE_CHECK((had_data ? p::set_env("JAGE_USER_DATA_DIR", data) : p::unset_env("JAGE_USER_DATA_DIR")) && (had_cache ? p::set_env("JAGE_USER_CACHE_DIR", cache) : p::unset_env("JAGE_USER_CACHE_DIR")));
}

// A user without a data folder: a call that asks for a name makes none, the one that writes a file of the engine makes it, inside its guard only.
JAGE_TEST(confine, the_engines_first_file_makes_its_data_folder_under_a_guard) {
    Folders f;
    const jage::test::TempDir user("confine-new-user");
    std::string was;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", was);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", p::join(user.path(), "data")));
    const std::string own = p::engine_data_directory();
    {
        const p::ConfinementScope held(f.given());
        JAGE_CHECK(!p::create_directories(p::join(own, "logs")) && !p::make_folder_of(p::join(user.path(), "data/Other/a.json")));
        {
            const p::EngineRootAccess guard(p::EngineRoot::EditorState, p::join(own, "logs"), p::EngineFolderOnly{});
            JAGE_CHECK(p::create_directories(p::join(own, "logs")));
        }
    }
    JAGE_CHECK(p::is_directory(p::join(own, "logs")) && p::remove_directory(p::join(user.path(), "data")));
    {
        const p::ConfinementScope held(f.given());
        const std::string file = p::join(own, "editor-layouts.json");
        const p::EngineRootAccess guard(p::EngineRoot::EditorState, file, p::EngineFolderOnly{});
        JAGE_CHECK(!p::write_text(file, "{}") && p::make_folder_of(file) && p::write_text(file, "{}"));
    }
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", was) : p::unset_env("JAGE_USER_DATA_DIR"));
}

JAGE_TEST(confine, the_game_folder_is_one_ordinary_folder_beside_the_engines) {
    const jage::test::TempDir user("confine-game");
    std::string data, cache;
    const bool had_data = p::get_env("JAGE_USER_DATA_DIR", data), had_cache = p::get_env("JAGE_USER_CACHE_DIR", cache);
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", p::join(user.path(), "data")) && p::set_env("JAGE_USER_CACHE_DIR", p::join(user.path(), "cache")));
    for (const std::string_view name : {"", ".", "..", "a/b", "a\\b", "a:b", "jage", "JAGE", "game.", "game ", "aux", "nul.txt", "a*b"}) {
        p::Confinement given;
        const bool admitted = p::admit_game(name, given);
        if (admitted) std::printf("    admitted: \"%s\"\n", std::string(name).c_str());
        JAGE_CHECK(!admitted && given.game_folders.empty() && given.game && given.game->empty());
    }
    p::Confinement given;
    JAGE_CHECK(p::admit_game("JAGE Test Game", given) && given.folders.empty() && given.game_folders.size() == 2 && *given.game == "JAGE Test Game" && !p::exists(p::user_data_directory("JAGE Test Game")));
#if !defined(_WIN32)
    p::Confinement linked;
    JAGE_CHECK(p::create_directories(p::engine_data_directory()));
    JAGE_CHECK(p::create_symlink(p::engine_data_directory(), p::join(user.path(), "data/Planted")) && !p::admit_game("Planted", linked) && linked.game_folders.empty());
#endif
    std::string error;
    {
        const p::ConfinementScope held(given);
        JAGE_CHECK(p::confined_game_name("Another Name", error) == "JAGE Test Game" && error.empty());
        const std::string own = p::join(p::user_data_directory("JAGE Test Game"), "preferences.json");
        std::string text;
        JAGE_CHECK(!p::create_directories(p::parent_path(own)) && !p::write_text(own, "{}"));
        {
            const p::CallMarks play = p::CallMarks::current().of_play();
            JAGE_CHECK(play == play.of_play() && play == p::CallMarks::current().of_play());
            const p::CallMarksScope as_player(play);
            JAGE_CHECK(p::create_directories(p::parent_path(own)) && p::write_text(own, "{}") && p::read_text(own, text) && text == "{}");
            JAGE_CHECK(!p::write_text(p::join(p::parent_path(own), "annotations/demo/inbox/a.json"), "{}") && !p::create_directories(p::join(p::parent_path(own), "Annotations")));
        }
        JAGE_CHECK(!p::read_text(own, text));
        // a path the engine names for a command does not take it for a folder of the call, as the inbox of a packaged build lies there
        JAGE_CHECK(!p::confinement_admits_write(own, error) && !p::confinement_admits_read(own, error));
        error.clear();
        JAGE_CHECK(!p::write_text(p::join(p::engine_data_directory(), "preferences.json"), "{}"));
    }
    {
        // the inbox of the packaged build is open where the starter granted it
        p::Confinement granted = given;
        granted.folders.push_back(p::join(given.game_folders.front(), "annotations"));
        const p::ConfinementScope held(granted);
        JAGE_CHECK(p::create_directories(granted.folders.back()) && p::write_text(p::join(granted.folders.back(), "a.json"), "{}"));
    }
    p::Confinement refused;
    JAGE_CHECK(!p::admit_game("aux", refused));
    {
        const p::ConfinementScope held(refused);
        JAGE_CHECK(p::confined_game_name("aux", error).empty() && error.find("product_name") != std::string::npos);
    }
    JAGE_CHECK(p::confined_game_name("aux", error) == "aux");
    JAGE_CHECK((had_data ? p::set_env("JAGE_USER_DATA_DIR", data) : p::unset_env("JAGE_USER_DATA_DIR")) && (had_cache ? p::set_env("JAGE_USER_CACHE_DIR", cache) : p::unset_env("JAGE_USER_CACHE_DIR")));
}
