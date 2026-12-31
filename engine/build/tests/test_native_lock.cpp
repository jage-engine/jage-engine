#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace p = jage::platform;
namespace b = jage::build;

namespace {

constexpr int kChildBudgetMs = 60000;  // a child process starting, or a lock handed over, on a loaded host
#if defined(_WIN32)
constexpr int kKilledHolderMs = 10000;  // Windows closes a terminated process's handles a moment after its process object is signalled
#else
constexpr int kKilledHolderMs = 0;  // the kernel drops the lock before the process can be reaped
#endif

std::string g_waiting;
jage::core::Severity g_waiting_severity = jage::core::Severity::Trace;
std::atomic<bool> g_waiting_seen{false};

void capture_waiting(const jage::core::Diagnostic& d, void*) {
    if (d.message.find("waiting") == std::string_view::npos) return;
    g_waiting = std::string(d.message);
    g_waiting_severity = d.severity;
    g_waiting_seen.store(true);
}

// The test executable as a second build (modes in main.cpp): it takes the lock and says "holding".
bool start_child(p::Process& child, std::span<const std::string_view> args) {
    std::string out;
    return child.start(p::ProgramClass::Engine, p::executable_path(), args) && child.read_until(out, "holding", kChildBudgetMs);
}

// A holder keeps the lock until a line arrives on its input.
bool start_holder(p::Process& holder, const std::string& lock) {
    const std::string_view args[] = {"native-lock-holder", lock};
    return start_child(holder, args);
}

}  // namespace

// Bug: the work folder belonged to the user who built first, and every other user of the machine could build no game.
JAGE_TEST(native_lock, a_user_who_cannot_own_the_shared_work_folder_builds_in_one_beside_it) {
    const jage::test::TempDir tmp("native-root", false);
    std::string root, error;
    const std::string free = tmp.child("free");
    JAGE_CHECK(b::native_work_root(free, root, error) && root == free && p::is_owner_only(free));
    JAGE_CHECK(b::native_work_root(free, root, error) && root == free);

    // a file at the name stands for what is not this user's folder
    const std::string taken = tmp.child("taken");
    std::string text, own;
    JAGE_CHECK(p::write_text(taken, "not a folder"));
    JAGE_CHECK(b::native_work_root(taken, own, error) && own.starts_with(taken + "-") && own.size() > taken.size() + 1 && p::is_owner_only(own));
    JAGE_CHECK(p::read_text(taken, text) && text == "not a folder");
    p::FileLock lock;
    JAGE_CHECK(b::lock_native_work(lock, p::join(own, "key.lock"), 0, error));
    lock.release();
    JAGE_CHECK(p::remove_directory(own) && p::write_text(own, "not a folder either"));
    JAGE_CHECK(!b::native_work_root(taken, root, error) && error.find(taken) != std::string::npos && error.find("remove " + own) != std::string::npos);

#if !defined(_WIN32)
    if (::geteuid() != 0) {
        std::printf("    another user's folder: skipped (needs uid 0 to make one)\n");
        return;
    }
    for (const ::mode_t mode : {::mode_t{0700}, ::mode_t{0755}, ::mode_t{0777}}) {
        const std::string foreign = tmp.child("foreign-" + std::to_string(mode));
        JAGE_CHECK(p::create_directories(foreign) && ::chown(foreign.c_str(), 65534, 65534) == 0 && ::chmod(foreign.c_str(), mode) == 0);
        JAGE_CHECK(p::owned_by_another(foreign) && b::native_work_root(foreign, root, error) && root == foreign + "-0" && !p::owned_by_another(root));
        struct ::stat st{};
        JAGE_CHECK(::stat(foreign.c_str(), &st) == 0 && st.st_uid == 65534 && (st.st_mode & 07777) == mode);
    }
#endif
}

// A killed build leaves nothing behind that blocks the next one, and a build that finds the lock held waits and says who holds it.
JAGE_TEST(native_lock, a_killed_holder_never_blocks_the_next_build) {
    const jage::test::TempDir dir_tmp_1("native-lock", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    std::string error;

    // the file a killed build of the older marker scheme left behind
    const std::string leftover = p::join(dir, "leftover.lock");
    JAGE_CHECK(p::write_text(leftover, "23792"));
    {
        p::FileLock lock;
        JAGE_CHECK(b::lock_native_work(lock, leftover, 0, error));
    }

    // a holder that is killed: the next build proceeds at once, without a wait on POSIX
    {
        const std::string lock_path = p::join(dir, "killed.lock");
        p::Process holder;
        JAGE_CHECK(start_holder(holder, lock_path));
        p::FileLock refused;
        error.clear();
        JAGE_CHECK(!b::lock_native_work(refused, lock_path, 0, error));
        JAGE_CHECK(error.find(std::to_string(holder.pid())) != std::string::npos);
        holder.kill();
        for (const jage::test::HangDeadline wait(kChildBudgetMs / 1000.0); (holder.running()) && wait.open();) p::sleep_ns(5'000'000);
        JAGE_CHECK(!holder.running());
        p::FileLock lock;
        error.clear();
        JAGE_CHECK(b::lock_native_work(lock, lock_path, kKilledHolderMs, error));
    }

    // a holder that ends its build: the waiting build names it, then takes the lock over
    {
        const std::string lock_path = p::join(dir, "waited.lock");
        p::Process holder;
        JAGE_CHECK(start_holder(holder, lock_path));
        g_waiting.clear();
        g_waiting_seen.store(false);
        std::atomic<bool> finished{false};
        void* previous_user = nullptr;
        const jage::core::DiagnosticSink previous = jage::core::diagnostic_sink(&previous_user);
        jage::core::set_diagnostic_sink(&capture_waiting, nullptr);
        {
            jage::test::Thread release([&] {
                for (const jage::test::HangDeadline wait(kChildBudgetMs / 1000.0); (!g_waiting_seen.load() && !finished.load()) && wait.open();) p::sleep_ns(5'000'000);
                JAGE_CHECK(holder.write("done\n"));
            });
            p::FileLock lock;
            error.clear();
            JAGE_CHECK(b::lock_native_work(lock, lock_path, kChildBudgetMs, error));
            finished.store(true);
            release.join();
        }
        jage::core::set_diagnostic_sink(previous, previous_user);
        jage::test::install_sink();
        std::printf("    the waiting build said: %s\n", g_waiting.c_str());
        JAGE_CHECK(g_waiting.find(std::to_string(holder.pid())) != std::string::npos);
        JAGE_CHECK(g_waiting_severity == jage::core::Severity::Warning);  // the CLI's sink drops anything below
        JAGE_CHECK(holder.wait(kChildBudgetMs) == 0);
    }
    JAGE_CHECK(p::remove_directory(dir));
}

// A compile ends with its killed build and holds the lock until then: the next build waits for its last process and for no whole compile.
JAGE_TEST(native_lock, a_killed_builds_compile_ends_and_then_frees_the_lock) {
    const jage::test::TempDir dir_tmp_2("native-lock-compile", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string lock_path = p::join(dir, "game.lock");
    p::Process build;
    const std::string_view args[] = {"native-lock-compile", lock_path, dir};
    JAGE_CHECK(start_child(build, args));
    for (const jage::test::HangDeadline wait(kChildBudgetMs / 1000.0); (!p::exists(p::join(dir, "compiling"))) && wait.open();) p::sleep_ns(5'000'000);
    std::string text;
    for (const jage::test::HangDeadline wait(kChildBudgetMs / 1000.0); !(p::read_text(p::join(dir, "compiling"), text) && text.ends_with('\n')) && wait.open();) p::sleep_ns(5'000'000);
    const std::uint32_t compiler = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    JAGE_CHECK(compiler != 0 && p::process_alive(compiler));
    p::FileLock lock;
    std::string error;
    JAGE_CHECK(!b::lock_native_work(lock, lock_path, 0, error));
    build.kill();
    for (const jage::test::HangDeadline wait(kChildBudgetMs / 1000.0); (build.running()) && wait.open();) p::sleep_ns(5'000'000);
    JAGE_CHECK(!build.running());
    // the compile would wait 120 s for `finish`, which nobody writes
    error.clear();
    JAGE_CHECK(b::lock_native_work(lock, lock_path, kChildBudgetMs, error));
    for (const jage::test::HangDeadline wait(5.0); p::process_alive(compiler) && wait.open();) p::sleep_ns(5'000'000);
    JAGE_CHECK(!p::process_alive(compiler));
    lock.release();
    JAGE_CHECK(p::remove_directory(dir));
}

// The compiler's variables are its own: a thread that reads this process's environment through the whole compile never sees them, and the compiler gets them.
JAGE_TEST(native_lock, a_native_compile_gives_the_compiler_its_variables_and_leaves_the_process_alone) {
    namespace j = jage::core::json;
    const jage::test::TempDir dir_tmp_3("native-environment", false);
    const std::string& dir = dir_tmp_3.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "runtime/csharp")) && p::write_text(p::join(dir, "runtime/csharp/Jage.Runtime.dll"), "runtime") && p::write_text(p::join(dir, "Game.dll"), "game"));
    // the test executable stands in for dotnet (main.cpp, "publish"): the folder DOTNET_ROOT names is where it reports
    j::Object aot = {{"dotnet", p::executable_path()}, {"home", dir}, {"rid", "test-rid"}, {"sdk_version", "test"}, {"runtime_version", std::to_string(p::current_process_id())}};
    JAGE_CHECK(p::write_text(p::join(dir, "runtime/runtime.json"), j::write(j::Object{{"aot", std::move(aot)}})));
    constexpr const char* kVariables[] = {"DOTNET_CLI_HOME", "NUGET_PACKAGES", "ZERO_AR_DATE", "MSBUILDDISABLENODEREUSE"};
    // what this process holds of them before the compile, whatever the harness set: the compile must change none of it, and the test changes none either
    struct Held { bool has = false; std::string value; };
    Held before[std::size(kVariables)];
    for (std::size_t i = 0; i < std::size(kVariables); ++i) before[i].has = p::get_env(kVariables[i], before[i].value);
    const auto changed = [&] {
        for (std::size_t i = 0; i < std::size(kVariables); ++i) {
            Held now;
            now.has = p::get_env(kVariables[i], now.value);
            if (now.has != before[i].has || now.value != before[i].value) return true;
        }
        return false;
    };
    std::atomic<bool> done{false}, seen{false}, read_while_compiling{false};
    {
        // the compiler waits for `finish`, so the reads after `compiling` appears happen while it holds its variables
        jage::test::Thread watcher([&] {
            while (!done.load()) {
                const bool compiling = p::exists(p::join(dir, "compiling"));
                if (changed()) seen.store(true);
                if (compiling) {
                    read_while_compiling.store(true);
                    (void)p::write_text(p::join(dir, "finish"), "1");
                    return;
                }
                p::sleep_ns(1'000'000);
            }
        });
        b::NativeGame game;
        game.assemblies = {p::join(dir, "Game.dll")};
        game.runtime = p::join(dir, "runtime");
        game.lock_wait_ms = 0;
        b::NativeGameResult result;
        std::string error;
        const bool built = b::compile_native_game(game, result, error);
        done.store(true);
        watcher.join();
        // the stand-in ends with an error: the compile reports it and names its work folder, which this test removes
        JAGE_CHECK(!built && error.find("NativeAOT did not compile the game (") != std::string::npos);
        const std::size_t from = error.find('(') + 1, to = error.find("):", from);
        if (to != std::string::npos) {
            const std::string work = error.substr(from, to - from);
            (void)p::remove_directory(work);
            (void)p::remove_file(work + ".lock");
        }
    }
    JAGE_CHECK(read_while_compiling.load() && !seen.load() && !changed());
    std::string reported;
    JAGE_CHECK(p::read_text(p::join(dir, "seen.txt"), reported));
    JAGE_CHECK(reported.find("ZERO_AR_DATE=1\n") != std::string::npos && reported.find("MSBUILDDISABLENODEREUSE=1\n") != std::string::npos);
    JAGE_CHECK(reported.find("NUGET_PACKAGES=") != std::string::npos && reported.find("DOTNET_CLI_HOME=") != std::string::npos);
    JAGE_CHECK(p::remove_directory(dir));
}

// Each entry of the NativeAOT cache keeps the text its key hashes, and a build reports the key and its input lines (manual 28, "Native game code").
JAGE_TEST(native_lock, a_cache_entry_keeps_the_text_its_key_hashes) {
    namespace j = jage::core::json;
    const jage::test::TempDir dir_tmp("native-key", false);
    const std::string& dir = dir_tmp.path();
    const std::string cache = p::join(dir, "cache");
    JAGE_CHECK(p::create_directories(p::join(dir, "runtime/csharp")) && p::write_text(p::join(dir, "runtime/csharp/Jage.Runtime.dll"), "runtime") && p::write_text(p::join(dir, "Game.dll"), "game"));
    JAGE_CHECK(p::write_text(p::join(dir, "publish-ok"), "1"));
    j::Object aot = {{"dotnet", p::executable_path()}, {"home", dir}, {"rid", "test-rid"}, {"sdk_version", "test"}, {"runtime_version", "key-" + std::to_string(p::current_process_id())}};
    JAGE_CHECK(p::write_text(p::join(dir, "runtime/runtime.json"), j::write(j::Object{{"aot", std::move(aot)}})));
    std::string had_cache;
    const bool cache_was_set = p::get_env("JAGE_NATIVE_CACHE", had_cache);
    JAGE_CHECK(p::set_env("JAGE_NATIVE_CACHE", cache));
    b::NativeGame game;
    game.assemblies = {p::join(dir, "Game.dll")};
    game.runtime = p::join(dir, "runtime");
    game.lock_wait_ms = 0;
    const auto compile = [&](b::NativeGameResult& r) {
        std::string error;
        const bool built = b::compile_native_game(game, r, error);
        if (!built) std::printf("compile_native_game: %s\n", error.c_str());
        return built;
    };
    b::NativeGameResult first, again, changed;
    const bool built_first = compile(first), built_again = compile(again);
    JAGE_CHECK(p::write_text(p::join(dir, "Game.dll"), "game, edited"));
    const bool built_changed = compile(changed);
    JAGE_CHECK(built_first && built_again && built_changed);
    // the key and its inputs: Jage.Runtime first, then the game, each by name and SHA-256
    const std::vector<std::string> inputs = {"Jage.Runtime.dll " + jage::core::sha256("runtime").hex(), "Game.dll " + jage::core::sha256("game").hex()};
    JAGE_CHECK(first.key.size() == 24 && !first.cached && first.key_inputs == inputs);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(p::join(cache, first.key), "key.txt"), text));
    JAGE_CHECK(jage::core::sha256(text).hex().substr(0, 24) == first.key);
    JAGE_CHECK(text.find("\n" + inputs[0] + "\n" + inputs[1]) != std::string::npos);
    // no machine path: no drive, no absolute folder of this machine, the test's own folder in either slash form
    std::string home, flat_text = text, flat_dir = dir;
    std::replace(flat_text.begin(), flat_text.end(), '\\', '/');
    std::replace(flat_dir.begin(), flat_dir.end(), '\\', '/');
    std::vector<std::string> machine = {":/", "/tmp/", "/var/", "/Users/", "/home/", "ProgramData", flat_dir};
    if (p::get_env("HOME", home) && !home.empty()) machine.push_back(home);
    if (p::get_env("USERPROFILE", home) && !home.empty()) machine.push_back(home);
    for (std::string m : machine) {
        std::replace(m.begin(), m.end(), '\\', '/');
        if (flat_text.find(m) != std::string::npos) std::printf("key.txt names %s\n", m.c_str());
        JAGE_CHECK(flat_text.find(m) == std::string::npos);
    }
    // the same inputs take the entry, with the same key and lines
    JAGE_CHECK(again.cached && again.key == first.key && again.key_inputs == first.key_inputs);
    // one changed byte moves the key, and the one line that differs names the file
    JAGE_CHECK(!changed.cached && changed.key != first.key && changed.key_inputs.size() == 2 && changed.key_inputs[0] == inputs[0]);
    JAGE_CHECK(changed.key_inputs[1] == "Game.dll " + jage::core::sha256("game, edited").hex());
    // and the two entries' key.txt differ in that one line
    std::string changed_text;
    JAGE_CHECK(p::read_text(p::join(p::join(cache, changed.key), "key.txt"), changed_text));
    const auto lines = [](const std::string& t) {
        std::vector<std::string> out;
        for (std::size_t at = 0; at <= t.size();) {
            const std::size_t end = std::min(t.find('\n', at), t.size());
            out.push_back(t.substr(at, end - at));
            at = end + 1;
        }
        return out;
    };
    const std::vector<std::string> before_lines = lines(text), after_lines = lines(changed_text);
    std::size_t differ = 0;
    std::string differing;
    JAGE_CHECK(before_lines.size() == after_lines.size());
    for (std::size_t i = 0; i < before_lines.size() && i < after_lines.size(); ++i)
        if (before_lines[i] != after_lines[i]) {
            ++differ;
            differing = after_lines[i];
        }
    JAGE_CHECK(differ == 1 && differing == changed.key_inputs[1]);
    JAGE_CHECK(cache_was_set ? p::set_env("JAGE_NATIVE_CACHE", had_cache) : p::unset_env("JAGE_NATIVE_CACHE"));
    for (const std::string& key : {first.key, changed.key}) {
#if defined(_WIN32)
        std::string program_data;
        if (p::get_env("ProgramData", program_data)) (void)p::remove_file(p::join(p::join(program_data, "jage-native"), key + ".lock"));
#else
        (void)p::remove_file("/tmp/jage-native/" + key + ".lock");
#endif
    }
    JAGE_CHECK(p::remove_directory(dir));
}
