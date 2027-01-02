#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <winevt.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include <cerrno>
#endif
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <mach/mach.h>
#include <membership.h>
#include <pthread/qos.h>
#include <sys/acl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#endif

#include <mutex>
#include <optional>

#include "jage/core/command.hpp"
#include "jage/core/file_access.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/output_commands.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/secret.hpp"
#include "jage/platform/stall_clock.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "alloc_hook.hpp"
#include "../src/common/file_internal.hpp"
#include "apple_symbol_class.hpp"
#include "command_line_win32.hpp"
#include "macos_foreground_reason.hpp"
#include "macos_window_focus.hpp"
#include "progress_steps.hpp"
#include "send_quit.hpp"
#include "wait_until.hpp"
#include "x11_cursor_translate.hpp"
#include "xinput_translate.hpp"

#include "held_privilege.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace p = jage::platform;

JAGE_TEST(path, helpers_fold_dots_and_split_names) {
    JAGE_CHECK(p::normalize("a/b/../c/./d/") == "a/c/d");
    JAGE_CHECK(p::normalize("/a//b/") == "/a/b");
    JAGE_CHECK(p::normalize("..") == "..");
    JAGE_CHECK(p::normalize("C:\\x\\..\\y") == "C:/y");
    // a leading double slash names a network share and stays; three or more slashes, and a double slash with no name after it, are one root
    JAGE_CHECK(p::normalize("\\\\server\\share\\shaders\\") == "//server/share/shaders" && p::normalize("//server/share/../x") == "//server/x");
    JAGE_CHECK(p::normalize("///a") == "/a" && p::normalize("//") == "/" && p::normalize("//server/..") == "/");
    JAGE_CHECK(p::join("a/", "/b") == "a/b" && p::join("", "b") == "b");
    JAGE_CHECK(p::file_name("x/y/z.tar.gz") == "z.tar.gz" && p::extension("x/y/z.tar.gz") == ".gz");
    JAGE_CHECK(p::extension(".hidden") == "" && p::parent_path("/a/b") == "/a" && p::parent_path("/a") == "/");
}

// A backslash separates names on Windows and is part of a name on POSIX.
JAGE_TEST(path, a_backslash_splits_names_on_windows_only) {
    const std::string_view layers = "C:\\game\\terrain\\layers.json";
    if (p::host_path_form() == p::PathForm::Windows) {
        JAGE_CHECK(p::parent_path(layers) == "C:\\game\\terrain" && p::file_name(layers) == "layers.json" && p::extension("C:\\x.y\\name") == "");
        JAGE_CHECK(p::parent_path("C:\\game/terrain\\a.png") == "C:\\game/terrain" && p::parent_path("\\a") == "\\");
        JAGE_CHECK(p::join("C:\\game\\", "a.png") == "C:\\game\\a.png" && p::join("C:\\game", "\\a.png") == "C:\\game/a.png");
    } else {
        JAGE_CHECK(p::parent_path(layers).empty() && p::file_name(layers) == layers && p::extension("a.y\\name") == ".y\\name");
        JAGE_CHECK(p::parent_path("/d/a\\b") == "/d" && p::join("a\\", "b") == "a\\/b");
    }
}

#if !defined(_WIN32)
// Bug: the folder "a\\b" was made as "a/b", another place than the one its caller had checked.
JAGE_TEST(path, a_folder_with_a_backslash_in_its_name_is_made_under_that_name) {
    const jage::test::TempDir dir("backslash-folder");
    JAGE_CHECK(p::create_directories(dir.child("a\\b/c")) && p::create_private_directories(dir.child("p\\q")));
    JAGE_CHECK(p::is_directory(dir.child("a\\b/c")) && p::is_directory(dir.child("p\\q")) && !p::exists(dir.child("a")) && !p::exists(dir.child("p")));
}
#endif

JAGE_TEST(path, named_volumes_are_absolute_through_join_normalize_parent_and_mount) {
    JAGE_CHECK(!p::named_volumes_available());
    JAGE_CHECK(p::volume_prefix_length("vol:/a/b") == 0 && !p::is_absolute("vol:/a/b"));
    JAGE_CHECK(p::join("vol:/", "vol:/a") == "vol:/vol:/a");
    {
        const p::ScopedNamedVolumes enable(true);
        JAGE_CHECK(p::named_volumes_available());
        JAGE_CHECK(p::volume_prefix_length("vol:/") == 5 && p::volume_prefix_length("data_0:/a/b") == 8 && p::volume_prefix_length("app-1:/x") == 7);
        JAGE_CHECK(p::volume_prefix_length("vol:a") == 0 && p::volume_prefix_length(":/a") == 0 && p::volume_prefix_length("1:/a") == 0 && p::volume_prefix_length("a/vol:/b") == 0);
        JAGE_CHECK(p::is_absolute("vol:/") && p::is_absolute("vol:/a/b") && p::is_absolute("data_0:/x") && !p::is_absolute("vol:a") && !p::is_absolute("lib:rhi/flat.slang"));
        JAGE_CHECK(p::join("vol:/", "a/b") == "vol:/a/b" && p::join("vol:/", "/a/b") == "vol:/a/b" && p::join("vol:/dir", "a/b") == "vol:/dir/a/b");
        JAGE_CHECK(p::join("vol:/dir", "vol:/a/b") == "vol:/a/b" && p::join("vol:/dir", "other:/x") == "other:/x" && p::join("/root", "vol:/a") == "vol:/a");
        JAGE_CHECK(p::normalize("vol:/") == "vol:/" && p::normalize("vol:///") == "vol:/" && p::normalize("vol:/a/..") == "vol:/" && p::normalize("vol:/..") == "vol:/");
        JAGE_CHECK(p::normalize("vol:/a//b/../c/./") == "vol:/a/c" && p::normalize("vol:/a/../../b") == "vol:/b" && p::normalize("vol:\\a\\..\\b") == "vol:/b");
        JAGE_CHECK(p::parent_path("vol:/a/b") == "vol:/a" && p::parent_path("vol:/a") == "vol:/" && p::parent_path("vol:/") == "vol:/");
        JAGE_CHECK(p::file_name("vol:/a/b.txt") == "b.txt" && p::file_name("vol:/b.txt") == "b.txt" && p::file_name("vol:/") == "");
        JAGE_CHECK(p::absolute_path("vol:/a/../b") == "vol:/b" && p::absolute_path("vol:/") == "vol:/");
        struct VolumeTree final : p::MountedTree {
            bool read(std::string_view rel, std::vector<std::uint8_t>& out) const override {
                if (rel != "dir/note.txt") return false;
                const std::string_view body = "volume-ok";
                out.assign(body.begin(), body.end());
                return true;
            }
            bool stat(std::string_view rel, p::FileInfo& out) const override {
                if (rel.empty() || rel == "dir") { out.directory = true; out.size = 0; out.modified_ns = 1; return true; }
                if (rel == "dir/note.txt") { out.directory = false; out.size = 9; out.modified_ns = 1; return true; }
                return false;
            }
            bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
        };
        p::mount("vol:/", std::make_shared<VolumeTree>());
        struct Unmount { ~Unmount() { p::unmount("vol:/"); } } unmount;
        std::string text;
        JAGE_CHECK(p::exists("vol:/") && p::is_directory("vol:/") && p::exists("vol:/dir/note.txt") && p::read_only_root("vol:/dir/note.txt") == "vol:/");
        JAGE_CHECK(p::read_text("vol:/dir/note.txt", text) && text == "volume-ok");
        JAGE_CHECK(!p::exists("other:/dir/note.txt"));
    }
    JAGE_CHECK(!p::named_volumes_available());
}

JAGE_TEST(file, write_read_list_map_and_remove) {
    const jage::test::TempDir dir_tmp_1("platform-test", false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "sub/deep")));
    JAGE_CHECK(p::is_directory(p::join(dir, "sub/deep")));
    const std::string f = p::join(dir, "a.txt");
    JAGE_CHECK(p::write_text(f, "hello\n"));
    std::string text;
    JAGE_CHECK(p::read_text(f, text) && text == "hello\n");
    p::FileInfo info;
    JAGE_CHECK(p::stat(f, info) && info.size == 6 && !info.directory && info.name == "a.txt" && info.modified_ns > 0);
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(dir, entries) && entries.size() == 2 && entries[0].name == "a.txt" && entries[1].directory);
    p::MappedFile m;
    JAGE_CHECK(m.open(f) && m.bytes().size() == 6 && std::memcmp(m.bytes().data(), "hello\n", 6) == 0);
    p::MappedFile m2 = std::move(m);
    JAGE_CHECK(!m.is_open() && m2.is_open());
    JAGE_CHECK(p::rename(f, p::join(dir, "b.txt")) && !p::exists(f) && p::exists(p::join(dir, "b.txt")));
    std::string rename_err;
    const std::string missing_from = p::join(dir, "no-such-file");
    const std::string missing_to = p::join(dir, "c.txt");
    JAGE_CHECK(!p::rename(missing_from, missing_to, &rename_err) && rename_err.find(missing_from) != std::string::npos && rename_err.find(missing_to) != std::string::npos);
    JAGE_CHECK(!p::read_text(p::join(dir, "missing"), text));
    JAGE_CHECK(p::remove_file(p::join(dir, "b.txt")) && !p::exists(p::join(dir, "b.txt")) && std::memcmp(m2.bytes().data(), "hello\n", 6) == 0);
    JAGE_CHECK(p::remove_directory(dir) && !p::exists(dir));
    JAGE_CHECK(!p::executable_path().empty() && p::exists(p::executable_path()));
    JAGE_CHECK(!p::user_cache_directory("jage-test").empty() && p::is_directory(p::user_cache_directory("jage-test")));
}

#if defined(_WIN32)
// The seam of the tests that lose a disk: no call finds or makes anything below the folder, a file that is open goes on.
JAGE_TEST(file, a_folder_that_is_gone_answers_no_call_and_keeps_its_open_files) {
    const jage::test::TempDir dir("gone-folder");
    const std::string folder = p::join(dir.path(), "project"), file = p::join(folder, "sub/a.txt"), beside = p::join(dir.path(), "project-2");
    JAGE_CHECK(p::create_directories(p::join(folder, "sub")) && p::create_directories(beside) && p::write_text(file, "a"));
    const p::ResolvedRoot root{folder};
    p::FileLock lock;
    std::string full, error, text;
    JAGE_CHECK(root.inside("sub/a.txt", full, error) && lock.acquire(p::join(folder, "claim.lock")));
    p::detail::set_gone_folder(folder);
    std::vector<p::FileInfo> all;
    const bool found = p::exists(folder) || p::exists(full) || p::is_directory(folder) || p::read_text(file, text) || p::list_directory(folder, all) || !p::resolved_path(folder).empty();
    const bool made = p::write_text(p::join(folder, "b.txt"), "b") || p::create_directories(p::join(folder, "new")) || p::rename(file, p::join(beside, "a.txt")) || p::remove_file(file);
    p::PathRefusal why = p::PathRefusal::None;
    const bool refused = !root.inside("sub/a.txt", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::RootMissing;
    const bool held = lock.write_note("held"), neighbour = p::is_directory(beside);
    p::detail::set_gone_folder({});
    JAGE_CHECK(!found && !made && refused && held && neighbour);
    JAGE_CHECK(root.inside("sub/a.txt", full, error) && p::read_text(full, text) && text == "a" && !p::exists(p::join(folder, "b.txt")) && !p::exists(p::join(folder, "new")));
    JAGE_CHECK(p::FileLock::read_note(p::join(folder, "claim.lock"), text) && text == "held");
}
#endif

JAGE_TEST(file, a_process_temp_directory_is_made_once_per_process_and_removed_at_exit) {
    const std::string dir = p::process_temp_directory();
    JAGE_CHECK(dir == p::process_temp_directory() && p::is_directory(dir));
    const jage::test::TempDir beside("process-temp-root", false);
    JAGE_CHECK(p::normalize(p::parent_path(dir)) == p::normalize(p::parent_path(beside.path())));
    const std::string_view name = p::file_name(dir);
    JAGE_CHECK(name.starts_with("jage-p-" + std::to_string(p::current_process_id()) + "-") && name.ends_with("-process"));
    const std::string_view args[] = {"process-temp"};
    const std::pair<std::string, std::string> environment[] = {{"JAGE_KEEP_TEST_TEMP", "0"}};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r, {}, environment) && r.exit_code == 0);
    std::string child = r.stdout_text;
    while (!child.empty() && (child.back() == '\n' || child.back() == '\r')) child.pop_back();
    JAGE_CHECK(p::file_name(child).starts_with("jage-p-") && child != dir);
    JAGE_CHECK(!child.empty() && !p::exists(child));
    // an end that runs no atexit handler removes it too
    const std::string_view now_args[] = {"process-temp", "now"};
    p::ProcessResult now;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), now_args, now, {}, environment) && now.exit_code == 0);
    while (!now.stdout_text.empty() && (now.stdout_text.back() == '\n' || now.stdout_text.back() == '\r')) now.stdout_text.pop_back();
    JAGE_CHECK(p::file_name(now.stdout_text).starts_with("jage-p-") && !p::exists(now.stdout_text));
    const std::pair<std::string, std::string> keep[] = {{"JAGE_KEEP_TEST_TEMP", "1"}};
    p::ProcessResult kept;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, kept, {}, keep) && kept.exit_code == 0);
    std::string left = kept.stdout_text;
    while (!left.empty() && (left.back() == '\n' || left.back() == '\r')) left.pop_back();
    JAGE_CHECK(!left.empty() && p::exists(p::join(left, ".jage-keep")) && p::exists(p::join(left, "left.txt")));
    JAGE_CHECK(left.empty() || p::remove_directory(left));
}

// A temp cleaner may take the folder of a long run away, and the name may be taken by the time it is made again.
JAGE_TEST(file, a_process_temp_directory_that_was_removed_is_made_again_and_never_on_a_taken_name) {
    const std::string dir = p::process_temp_directory();
    JAGE_CHECK(p::is_owner_only(dir));
    JAGE_CHECK(p::remove_directory(dir) && !p::exists(dir));
    JAGE_CHECK(p::process_temp_directory() == dir && p::is_directory(dir) && p::is_owner_only(dir));
    JAGE_CHECK(p::remove_directory(dir) && p::write_text(dir, "another's"));
    const std::string next = p::process_temp_directory();
    std::string text;
    JAGE_CHECK(next != dir && p::is_directory(next) && p::is_owner_only(next) && p::read_text(dir, text) && text == "another's");
    JAGE_CHECK(p::process_temp_directory() == next && p::remove_file(dir));
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define JAGE_PLATFORM_TESTS_TSAN 1
#endif
#endif

// Bug: a signal that came while a file was being opened made it an unreadable file. Each open here waits for the pipe's writer, who comes after the signals.
JAGE_TEST(file, an_open_a_signal_interrupts_goes_on_until_the_file_is_open) {
    const jage::test::TempDir dir("file-open-signal");
    const std::string pipe = dir.child("pipe");
    JAGE_CHECK(p::make_fifo(pipe));
    if (!p::exists(pipe)) return;
    // SIGURG: no handler of the engine or of a runtime takes it, and one that comes late does nothing
    static std::atomic<int> caught;
    struct sigaction counting{}, before{};
    counting.sa_handler = [](int) { caught.fetch_add(1); };
    sigemptyset(&counting.sa_mask);
    JAGE_CHECK(::sigaction(SIGURG, &counting, &before) == 0 && (before.sa_handler == SIG_DFL || before.sa_handler == SIG_IGN));
    const pthread_t opener = ::pthread_self();
    constexpr int kSignals = 50;
    // `opens` gives the reason of a failed open, empty when it went through
    const auto goes_on = [&](const std::function<std::string()>& opens) {
        caught.store(0);
        int sent = 0;
        std::atomic<bool> begun{false}, ended{false};
        std::thread other([&] {
            const jage::test::HangDeadline most(20.0);
            while (!begun.load() && most.open()) p::sleep_ns(100'000);
            while (sent < kSignals && !ended.load() && most.open()) {
                if (::pthread_kill(opener, SIGURG) != 0) break;
                ++sent;
#if !defined(JAGE_PLATFORM_TESTS_TSAN)
                // ThreadSanitizer can defer the handler until the blocking call returns.
                while (caught.load() < sent && !ended.load() && most.open()) p::sleep_ns(100'000);
#endif
                p::sleep_ns(1'000'000);
            }
            // with a reader of its own the writer's open waits for nobody, also when the opener gave up
            const int look = ::open(pipe.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC), to = ::open(pipe.c_str(), O_WRONLY | O_CLOEXEC);
            int left = ::write(to, "bytes", 5) == 5 ? 5 : 0;
            while (left > 0 && !ended.load() && ::ioctl(look, FIONREAD, &left) == 0) p::sleep_ns(100'000);
            (void)::close(to);
            (void)::close(look);
        });
        begun.store(true);
        const std::string why = opens();
        ended.store(true);
        other.join();
        std::printf("    %d signals sent, %d handled, then %s\n", sent, caught.load(), why.empty() ? "the file was open" : why.c_str());
#if defined(JAGE_PLATFORM_TESTS_TSAN)
        return why.empty() && sent == kSignals;
#else
        return why.empty() && sent == kSignals && caught.load() == kSignals;
#endif
    };
    std::vector<std::uint8_t> bytes;
    std::string text, error;
    JAGE_CHECK(goes_on([&] { return p::read_file(pipe, bytes) ? std::string() : p::read_failure(pipe); }));
    JAGE_CHECK(std::string(bytes.begin(), bytes.end()) == "bytes");
    JAGE_CHECK(goes_on([&] {
        return !p::read_file_bounded(pipe, 4, bytes) && errno == EFBIG && bytes.empty() ? std::string() : "pipe exceeded its limit";
    }));
    JAGE_CHECK(goes_on([&] { return jage::core::read_file_text(pipe, text) ? std::string() : p::read_failure(pipe); }) && text == "bytes");
    // and an open through a folder's handle
    p::HeldFolder held;
    JAGE_CHECK(held.open(dir.path(), error) && goes_on([&] { return held.mark_executable_below("pipe", error) ? std::string() : error; }));
    JAGE_CHECK(::sigaction(SIGURG, &before, nullptr) == 0);
}

namespace {
// Ends the first `times` attempts of `call` as a signal does and counts all of them.
struct Interrupted {
    static inline const char* call = nullptr;
    static inline std::atomic<int> left{0}, asked{0};
    Interrupted(const char* what, int times) {
        call = what;
        left.store(times);
        asked.store(0);
        p::detail::set_interrupt_fault([](const char* c) {
            if (std::string_view(c) != call) return false;
            asked.fetch_add(1);
            return left.fetch_sub(1) > 0;
        });
    }
    ~Interrupted() { p::detail::set_interrupt_fault(nullptr); }
    Interrupted(const Interrupted&) = delete;
    Interrupted& operator=(const Interrupted&) = delete;
};
// `work` succeeds while two attempts of `call` in it end with EINTR, and it asked a third time.
bool goes_on_past_a_signal(const char* call, const char* what, const std::function<bool()>& work) {
    const Interrupted signals(call, 2);
    const bool done = work();
    std::printf("    %s, %s: %d attempts, %s\n", what, call, Interrupted::asked.load(), done ? "done" : "failed");
    return done && Interrupted::asked.load() >= 3;
}
std::string words_of(int err) { return std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ")"; }
}  // namespace

// Bug: a signal that came while a folder was opened or read made it a folder that cannot be listed, and a removal gave up.
JAGE_TEST(file, a_listing_a_signal_interrupts_goes_on_to_the_end_of_the_folder) {
    const jage::test::TempDir dir("file-listing-signal");
    const auto tree = [&](const char* name) {
        const std::string folder = dir.child(name);
        JAGE_CHECK(p::create_directories(p::join(folder, "sub")) && p::write_text(p::join(folder, "a.txt"), "x") && p::write_text(p::join(folder, "sub/b.txt"), "x"));
        return folder;
    };
    const std::string kept = tree("kept");
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.path(), error));
    std::vector<p::FileInfo> out;
    for (const char* call : {"opendir", "readdir"}) {
        JAGE_CHECK(goes_on_past_a_signal(call, "list_directory", [&] { return p::list_directory(kept, out) && out.size() == 2; }));
        JAGE_CHECK(goes_on_past_a_signal(call, "list_directory_all", [&] { return p::list_directory_all(kept, out) && out.size() == 2; }));
        JAGE_CHECK(goes_on_past_a_signal(call, "list_names", [&] { return p::detail::list_names(kept, out) && out.size() == 2; }));
        const std::string gone = tree("gone");
        JAGE_CHECK(goes_on_past_a_signal(call, "remove_directory", [&] { return p::remove_directory(gone) && !p::exists(gone); }));
    }
    for (const char* call : {"fdopendir", "readdir"}) {
        const std::string gone = tree("held");
        JAGE_CHECK(goes_on_past_a_signal(call, "remove_tree_below", [&] { return held.remove_tree_below("held", error) && !p::exists(gone); }));
    }
#if defined(__linux__) && !defined(__ANDROID__)
    // the system's own folders: the processes, the power supplies and the volumes
    std::string id;
    JAGE_CHECK(goes_on_past_a_signal("opendir", "processes_for_executable", [] { return p::processes_for_executable("/bin/none-of-this-name").empty(); }));
    JAGE_CHECK(goes_on_past_a_signal("opendir", "power_source", [] { (void)p::power_source(); return true; }));
    JAGE_CHECK(goes_on_past_a_signal("opendir", "volume_of", [&] { return p::volume_of(dir.path(), id) && !id.empty(); }));
#endif
}

// Bug: a removal took the names it had read before a listing broke off for the whole folder and removed them.
JAGE_TEST(file, a_folder_whose_listing_breaks_off_is_not_removed) {
    const jage::test::TempDir dir("file-remove-breaks");
    const std::string cut = dir.child("cut");
    JAGE_CHECK(p::create_directories(cut) && p::set_file_mode(cut, 0755));
    for (const char* f : {"a.txt", "b.txt", "c.txt"}) JAGE_CHECK(p::write_text(p::join(cut, f), "x"));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.path(), error));
    std::vector<p::FileInfo> left;
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/cut"); });
    const bool removed = p::remove_directory(cut);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!removed && p::list_directory(cut, left) && left.size() == 3 && p::file_mode(cut) == 0755);
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/cut"); });
    const bool below = held.remove_tree_below("cut", error);
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(!below && p::list_directory(cut, left) && left.size() == 3 && error.starts_with("cannot list ") && error.ends_with(": " + words_of(EIO)));
    JAGE_CHECK(p::remove_directory(cut) && !p::exists(cut));
}

namespace {
struct Writer {
    const char* name;
    std::function<bool()> write;
    bool closes = true;  // the file's close is part of the answer
};
// Every function that writes a whole file and flushes it, each to a name of its own below `dir`.
std::vector<Writer> whole_file_writers(const std::string& dir, const p::HeldFolder& held, std::string& error) {
    const auto to = [dir](const char* name) { return p::join(dir, name); };
    const auto text = [](const std::string& path) { std::string out; return p::read_text(path, out) && out == "text"; };
    static const std::vector<std::uint8_t> bytes{'t', 'e', 'x', 't'};
    static bool there = false;
#if defined(__APPLE__)
    constexpr bool kCopyCloses = false;  // a clone is flushed through a descriptor that wrote nothing
#else
    constexpr bool kCopyCloses = true;
#endif
    JAGE_CHECK(p::write_text(to("source"), "text"));
    return {
        {"write_file", [=] { return p::write_file(to("write"), bytes) && text(to("write")); }},
        {"write_file_below", [=, &error] { return p::write_file_below(dir, "write-below", bytes, error) && text(to("write-below")); }},
        {"write_below", [=, &held, &error] { return held.write_below("held-write", bytes, error) && text(to("held-write")); }},
        {"create_below", [=, &held, &error] { return held.create_below("held-create", bytes, there, error) && text(to("held-create")) && p::remove_file(to("held-create")); }},
        {"copy_below", [=, &held, &error] { return held.copy_below(to("source"), "held-copy", there, nullptr, error) && text(to("held-copy")) && p::remove_file(to("held-copy")); }, kCopyCloses},
        {"copy_file", [=] { return p::copy_file(to("source"), to("copy")) && text(to("copy")) && p::remove_file(to("copy")); }, kCopyCloses},
        {"create_exclusive", [=] { return p::create_exclusive(to("exclusive"), bytes, nullptr, true) && text(to("exclusive")) && p::remove_file(to("exclusive")); }},
        {"create_private", [=] { return p::create_private(to("private"), bytes) && text(to("private")) && p::remove_file(to("private")); }},
    };
}
}  // namespace

// Bug: a signal that came during the flush made a write a failed one, and the whole file was thrown away.
JAGE_TEST(file, a_flush_a_signal_interrupts_goes_on_and_the_file_is_written) {
    const jage::test::TempDir dir("file-flush-signal");
    p::HeldFolder held;
    std::string error, text;
    JAGE_CHECK(held.open(dir.path(), error));
    for (const Writer& w : whole_file_writers(dir.path(), held, error)) JAGE_CHECK(goes_on_past_a_signal("fsync", w.name, w.write));
    JAGE_CHECK(goes_on_past_a_signal("mkstemp", "write_file", [&] { return p::write_text(dir.child("temp"), "x"); }));
    JAGE_CHECK(p::write_text(dir.child("new"), "text"));
    JAGE_CHECK(goes_on_past_a_signal("fsync", "replace_file", [&] { return p::replace_file(dir.child("new"), dir.child("old")) && p::read_text(dir.child("old"), text) && text == "text"; }));
    JAGE_CHECK(goes_on_past_a_signal("fsync", "sync_directory", [&] { return p::sync_directory(dir.path()); }));
    p::AppendFile log;
    JAGE_CHECK(log.open(dir.child("log")) && log.write("line\n"));
    JAGE_CHECK(goes_on_past_a_signal("fsync", "AppendFile::sync", [&] { return log.sync(); }));
#if defined(__APPLE__)
    constexpr const char* kFull = "F_FULLFSYNC";  // begun again too, instead of the plain flush in its place
#else
    constexpr const char* kFull = "fsync";
#endif
    JAGE_CHECK(goes_on_past_a_signal(kFull, "sync_file", [&] { return p::sync_file(dir.child("old")); }));
}

// Bug: a signal at the close of a flushed file made it a failed write. A second close could end another file, whose number it is by then.
JAGE_TEST(file, a_close_a_signal_interrupts_after_the_flush_is_no_failed_write_and_is_not_repeated) {
    const jage::test::TempDir dir("file-close-signal");
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.path(), error));
    static int closes, next;
    for (const Writer& w : whole_file_writers(dir.path(), held, error)) {
        closes = 0;
        next = -1;
        p::detail::set_interrupt_fault([](const char* call) {
            if (std::string_view(call) != "close") return false;
            if (++closes == 1) next = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            return true;
        });
        const bool done = w.write();
        p::detail::set_interrupt_fault(nullptr);
        std::printf("    %s: %d closes, %s\n", w.name, closes, done ? "done" : "failed");
        JAGE_CHECK(done && closes == (w.closes ? 1 : 0) && (!w.closes || (next >= 0 && ::fcntl(next, F_GETFD) >= 0)));
        if (next >= 0) (void)::close(next);
    }
    // without a flush nobody knows where the bytes are: no file is left that counts as written
    const std::string plain = dir.child("plain");
    p::detail::set_interrupt_fault([](const char* call) { return std::string_view(call) == "close"; });
    const bool made = p::create_exclusive(plain, std::vector<std::uint8_t>{'t', 'e', 'x', 't'}, nullptr, false);
    p::detail::set_interrupt_fault(nullptr);
    JAGE_CHECK(!made && !p::exists(plain));
}

// Bug: a write that failed could not say why. What is told of it on the way, the full disk and a held folder's refusal, leaves the system's error as it was.
JAGE_TEST(file, a_failed_write_tells_the_systems_reason_past_its_clean_up_and_its_messages) {
    const jage::test::TempDir dir("file-write-reason");
    const auto why = [](const std::string& path) { return p::write_text(path, "x") ? std::string("written") : p::write_failure(path); };
    const std::string taken = dir.child("taken"), file = dir.child("file"), below = p::join(file, "sub");  // a folder with a file in it at the first name
    JAGE_CHECK(p::create_directories(taken) && p::write_text(p::join(taken, "a.txt"), "x") && p::write_text(file, "x"));
    const std::string missing = why(dir.child("none/a.txt")), folder = p::create_directories(below) ? std::string("made") : p::write_failure(below);
    // a sink's output sets an error of its own, as the first line to a stream that is no terminal does
    static int told;
    told = 0;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic&, void*) { ++told; errno = ENOTTY; }, nullptr);
    p::detail::set_free_disk_bytes(300'000);
    const std::string over = why(taken);
    p::detail::set_free_disk_bytes(-1);
    p::HeldFolder held;
    std::string error, routed;
    JAGE_CHECK(held.open(dir.path(), error));
    {
        const p::WritesThrough through(held, dir.path());
        routed = why(taken);
    }
    jage::test::install_sink();
    JAGE_CHECK(told >= 2);
    // the system has no file left to give, as when its table is full
    struct rlimit before{};
    JAGE_CHECK(::getrlimit(RLIMIT_NOFILE, &before) == 0);
    struct rlimit none = before;
    none.rlim_cur = 0;
    const std::string last = dir.child("last");
    JAGE_CHECK(::setrlimit(RLIMIT_NOFILE, &none) == 0);
    const bool written = p::write_text(last, "x");
    const int err = errno;
    (void)::setrlimit(RLIMIT_NOFILE, &before);
    errno = err;
    const std::string full = p::write_failure(last);
    for (const std::string& s : {missing, over, folder, routed, full}) std::printf("    %s\n", s.c_str());
    JAGE_CHECK(missing == words_of(ENOENT) && over == words_of(EISDIR) && folder == words_of(ENOTDIR) && routed == words_of(EISDIR));
    JAGE_CHECK(!written && full == words_of(EMFILE));
}
#endif

#if !defined(_WIN32) && !defined(__ANDROID__)
JAGE_TEST(file, an_output_file_and_the_commands_that_write_one_take_a_pipe) {
    int ends[2] = {-1, -1};
    JAGE_CHECK(::pipe(ends) == 0);
    const auto name = [](int fd) { return "/dev/fd/" + std::to_string(fd); };
    {
        p::OutputFile out;
        JAGE_CHECK(out.open(name(ends[1])) && out.write("ab") && out.write("cd") && !out.write_at(0, "X"));
    }
    JAGE_CHECK(jage::core::write_file_text(name(ends[1]), "ef"));
    ::close(ends[1]);
    std::string text;
    JAGE_CHECK(jage::core::read_file_text(name(ends[0]), text) && text == "abcdef");
    ::close(ends[0]);
    // a capture that does not reach its file is no success
    p::link_output_commands();
    const jage::core::Command* profile = jage::core::find_command("profile");
    JAGE_CHECK(profile != nullptr && ::pipe(ends) == 0);
    ::close(ends[0]);
    void (*const before)(int) = ::signal(SIGPIPE, SIG_IGN);
    const std::string file = name(ends[1]);
    const std::string_view args[] = {"--out", file};
    std::vector<std::string> errors;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &errors);
    const int code = profile != nullptr ? profile->fn(args) : 0;
    jage::test::install_sink();
    (void)::signal(SIGPIPE, before);
    ::close(ends[1]);
    JAGE_CHECK(code == 1 && errors.size() == 1 && errors[0] == "profile: cannot write the capture");
}
#endif

#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX)
// A child made by fork that ends through exit leaves its parent's folder; one that asks gets a folder named by its own pid, gone at its exit.
// For the suite run alone (ctest's platform.file): the child exits through every exit handler the test process registered.
JAGE_TEST(file, a_forked_child_leaves_the_parents_process_temp_directory_and_gets_its_own) {
    const std::string dir = p::process_temp_directory();
    JAGE_CHECK(p::write_text(p::join(dir, "parent.txt"), "p"));
    const jage::test::TempDir out("fork-child");
    const std::string note = out.child("child.txt");
    for (const bool asks : {false, true}) {
        std::fflush(stdout);
        const pid_t pid = ::fork();
        if (pid == 0) {
            if (asks) {
                const std::string mine = p::process_temp_directory();
                const bool own = mine != dir && p::file_name(mine).starts_with("jage-p-" + std::to_string(::getpid()) + "-") && p::is_directory(mine);
                std::exit(own && p::write_text(note, mine) ? 0 : 3);
            }
            std::exit(0);
        }
        JAGE_CHECK(pid > 0);
        int status = -1;
        pid_t reaped = 0;
        const jage::test::HangDeadline deadline;
        while (pid > 0 && (reaped = ::waitpid(pid, &status, WNOHANG)) == 0 && deadline.open()) p::sleep_ns(10'000'000);
        if (pid > 0 && reaped == 0) { (void)::kill(pid, SIGKILL); reaped = ::waitpid(pid, &status, 0); status = -1; }
        JAGE_CHECK(pid > 0 && reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        JAGE_CHECK(p::is_directory(dir) && p::exists(p::join(dir, "parent.txt")));
    }
    std::string mine, keep;
    JAGE_CHECK(p::read_text(note, mine) && !mine.empty() && ((p::get_env("JAGE_KEEP_TEST_TEMP", keep) && keep == "1") || !p::exists(mine)));
    JAGE_CHECK(p::process_temp_directory() == dir);
}
#endif

// The header a writer rewrites at its start after the data; a disk read sees the file a mount at its folder hides.
JAGE_TEST(file, an_output_file_rewrites_its_start_in_place_and_a_disk_read_passes_a_mount) {
    const jage::test::TempDir tmp("output-file");
    const std::string f = tmp.child("out.bin");
    {
        p::OutputFile out;
        JAGE_CHECK(out.open(f) && out.write("....") && out.write("data") && out.write_at(0, "HEAD") && out.write("!") && out.write_at(11, "Z"));
    }
    std::string text;
    JAGE_CHECK(p::read_text(f, text) && text == std::string("HEADdata!\0\0Z", 12));
    {
        p::OutputFile again;
        JAGE_CHECK(again.open(f) && again.write("new"));
    }
    JAGE_CHECK(p::read_text(f, text) && text == "new");
    struct Tree final : p::MountedTree {
        bool read(std::string_view, std::vector<std::uint8_t>& out) const override { out = {'m'}; return true; }
        bool stat(std::string_view, p::FileInfo& out) const override { out = {}; out.size = 1; return true; }
        bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
    };
    const std::string root = p::normalize(tmp.path());
    p::mount(root, std::make_shared<Tree>());
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(f, bytes) && bytes == std::vector<std::uint8_t>{'m'});
    JAGE_CHECK(p::read_disk_file(f, bytes) && (bytes == std::vector<std::uint8_t>{'n', 'e', 'w'}));
    std::vector<std::string> warnings;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &warnings);
    p::OutputFile below;
    JAGE_CHECK(!below.open(p::join(root, "other.bin")));
    jage::test::install_sink();
    p::unmount(root);
    JAGE_CHECK(warnings.size() == 1 && warnings[0].find(root + ", a read-only mount") != std::string::npos);
}

JAGE_TEST(file, a_stdout_capture_hands_over_what_printf_wrote_and_removes_its_file) {
    const jage::test::TempDir tmp("stdout-capture");
    const std::string f = tmp.child("out.txt");
#if !defined(_WIN32)
    struct ::stat before{};
    JAGE_CHECK(::fstat(::fileno(stdout), &before) == 0);
    const auto restored = [&before] { struct ::stat now{}; return ::fstat(::fileno(stdout), &now) == 0 && now.st_dev == before.st_dev && now.st_ino == before.st_ino; };
    const auto redirected = [&restored] { return !restored(); };
#else
    const auto restored = [] { return true; };
    const auto redirected = [] { return true; };
#endif
    p::StdoutCapture capture;
    JAGE_CHECK(capture.begin(f) && redirected());
    JAGE_CHECK(!capture.begin(tmp.child("second.txt")) && !p::exists(tmp.child("second.txt")));
    std::printf("captured %d\n", 7);
    std::string out;
    JAGE_CHECK(capture.end(out) && out == "captured 7\n" && !p::exists(f) && restored());
    JAGE_CHECK(!capture.end(out));
    {
        p::StdoutCapture left;
        JAGE_CHECK(left.begin(f));
    }
    JAGE_CHECK(!p::exists(f) && restored());
    p::StdoutCapture refused;
    JAGE_CHECK(!refused.begin(tmp.child("no-such-folder/out.txt")) && restored());
}

JAGE_TEST(file, a_protocol_keeps_standard_output_to_itself_and_gives_it_back) {
    const jage::test::TempDir tmp("protocol-output");
    p::StdoutCapture capture;
    JAGE_CHECK(capture.begin(tmp.child("out.txt")));
    bool taken = false, again = true, written = false;
    {
        p::ProtocolOutput answers;
        taken = answers.take();
        again = answers.take();
        std::printf("    this line belongs on standard error\n");
        written = answers.write("{\"id\":1}\n");
    }
    std::printf("after\n");
    std::string out;
    JAGE_CHECK(capture.end(out) && taken && !again && written && out == "{\"id\":1}\nafter\n");
}

JAGE_TEST(file, a_relative_path_is_made_absolute_against_the_working_directory_and_a_rooted_one_keeps_its_root) {
    const jage::test::TempDir tmp("platform-absolute");
    const std::string& dir = tmp.path();
    JAGE_CHECK(p::create_directories(p::join(dir, "sub")));
    const std::string before = p::current_directory();
    const bool moved = p::set_current_directory(dir);
    const std::string here = p::normalize(p::current_directory());
    const std::string sub = p::absolute_path("sub/../sub/./a.txt"), self = p::absolute_path("."), plain = p::absolute_path("sub"), rooted = p::absolute_path(p::join(dir, "x/../y")), empty = p::absolute_path("");
    const bool back = p::set_current_directory(before);
    JAGE_CHECK(moved && back && p::current_directory() == before);
    JAGE_CHECK(sub == p::join(here, "sub/a.txt") && self == here && plain == p::join(here, "sub"));
    JAGE_CHECK(rooted == p::normalize(p::join(dir, "y")) && empty.empty() && p::absolute_path("/a/./b/") == "/a/b");
    if (p::host_path_form() == p::PathForm::Windows) JAGE_CHECK(p::absolute_path("C:\\x\\..\\y") == "C:/y");
}

// A listing marks the entries that are links themselves, from the listing's own type, so a caller needs no lstat per entry.
JAGE_TEST(file, a_listing_marks_its_links) {
    const jage::test::TempDir dir("file-listing-links");
    JAGE_CHECK(p::create_directories(dir.child("list/sub")) && p::create_directories(dir.child("away")) && p::write_text(dir.child("list/plain.txt"), "x"));
    JAGE_CHECK(p::create_directory_link(dir.child("away"), dir.child("list/folder-link")) && p::create_directory_link(dir.child("list/sub"), dir.child("list/inside-link")));
    std::size_t links = 2;
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(dir.child("list/plain.txt").c_str(), dir.child("list/file-link").c_str()) == 0);
    links = 3;
#endif
    std::vector<p::FileInfo> listed;
    JAGE_CHECK(p::list_directory(dir.child("list"), listed) && listed.size() == links + 2);
    for (const p::FileInfo& f : listed) JAGE_CHECK(f.link == (f.name == "folder-link" || f.name == "inside-link" || f.name == "file-link"));
}

// The full listing names a link whose target is missing as a link; the plain listing passes over it.
JAGE_TEST(file, the_full_listing_names_a_dangling_link) {
    const jage::test::TempDir dir("file-listing-dangling");
    JAGE_CHECK(p::create_directories(dir.child("list/sub")) && p::create_directories(dir.child("gone")) && p::write_text(dir.child("list/plain.txt"), "x"));
    JAGE_CHECK(p::create_directory_link(dir.child("gone"), dir.child("list/dangling")) && p::remove_directory(dir.child("gone")));
    std::vector<p::FileInfo> all;
    JAGE_CHECK(p::list_directory_all(dir.child("list"), all) && all.size() == 3);
    for (const p::FileInfo& f : all) JAGE_CHECK(f.link == (f.name == "dangling") && (f.link || f.directory == (f.name == "sub")));
    JAGE_CHECK(all.size() == 3 && all[0].name == "dangling" && all[1].name == "plain.txt" && all[2].name == "sub");
}

// Bug: a read error in the middle of a folder looked like its end, so a caller took a part of the names for all of them.
JAGE_TEST(file, a_listing_that_breaks_off_is_an_error_and_keeps_what_was_read) {
    const jage::test::TempDir dir("file-listing-breaks");
    for (const char* f : {"cut/a.txt", "cut/b.txt", "cut/c.txt", "whole/a.txt", "whole/b.txt"}) JAGE_CHECK(p::create_directories(std::string(p::parent_path(dir.child(f)))) && p::write_text(dir.child(f), "x"));
    JAGE_CHECK(p::create_directories(dir.child("empty")));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/cut"); });
    std::vector<p::FileInfo> cut, all, beneath, whole, empty;
    const bool listed = p::list_directory(dir.child("cut"), cut), listed_all = p::list_directory_all(dir.child("cut"), all), listed_beneath = p::list_directory_beneath(dir.child("cut"), dir.path(), beneath);
    const bool others = p::list_directory(dir.child("whole"), whole) && p::list_directory(dir.child("empty"), empty);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!listed && !listed_all && !listed_beneath && cut.size() == 1 && all.size() == 1 && beneath.size() == 1);
    JAGE_CHECK(others && whole.size() == 2 && empty.empty());
    JAGE_CHECK(p::list_directory(dir.child("cut"), cut) && cut.size() == 3);
}

// Bug: names nothing may be read of were left out, and the listing of a folder without its search permission passed for a whole and empty one.
JAGE_TEST(file, a_listing_with_names_the_system_says_nothing_of_is_an_error) {
    const jage::test::TempDir dir("file-listing-closed");
    const std::string closed = dir.child("closed");
    JAGE_CHECK(p::create_directories(closed) && p::write_text(p::join(closed, "a.txt"), "x") && p::write_text(p::join(closed, "b.txt"), "x"));
    JAGE_CHECK(p::set_file_mode(closed, 0600));
    const bool skipped = p::exists(p::join(closed, "a.txt"));
    std::vector<p::FileInfo> plain, all, beneath, if_there;
    const bool listed = p::list_directory(closed, plain), listed_all = p::list_directory_all(closed, all);
    const bool listed_beneath = p::list_directory_beneath(closed, dir.path(), beneath), known = p::list_if_there(closed, if_there);
    JAGE_CHECK(p::set_file_mode(closed, 0700));
    if (skipped) std::printf("    skipped: this user, or this system, reads past the mode of a folder\n");
    else JAGE_CHECK(!listed && !listed_all && !listed_beneath && !known);
    JAGE_CHECK(p::list_directory(closed, plain) && plain.size() == 2);
#if !defined(_WIN32)
    // a link to nothing is no such name
    JAGE_CHECK(p::create_symlink(dir.child("gone"), p::join(closed, "dead")));
    JAGE_CHECK(p::list_directory(closed, plain) && plain.size() == 2 && p::list_directory_beneath(closed, dir.path(), beneath) && beneath.size() == 2 && p::list_directory_all(closed, all) && all.size() == 3);
#endif
}

// Bug: a name whose data could not be had for a moment, or whose link leads where the user may not look, was left out and the listing passed for whole.
JAGE_TEST(file, a_listing_with_a_name_it_could_not_look_at_is_an_error) {
#if defined(_WIN32)
    std::printf("    skipped: a listing on Windows has the data of its entries itself\n");
#else
    const jage::test::TempDir dir("file-listing-look");
    const std::string folder = dir.child("folder"), shut = dir.child("shut");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, "a.txt"), "x") && p::write_text(p::join(folder, "b.txt"), "x"));
    std::vector<p::FileInfo> plain, all, beneath;
    p::detail::set_look_fault([](std::string_view path) { return path.ends_with("/folder/b.txt"); });
    const bool listed = p::list_directory(folder, plain), listed_all = p::list_directory_all(folder, all), listed_beneath = p::list_directory_beneath(folder, dir.path(), beneath);
    p::detail::set_look_fault(nullptr);
    JAGE_CHECK(!listed && !listed_all && !listed_beneath && plain.size() == 1 && all.size() == 1 && beneath.size() == 1);
    JAGE_CHECK(p::list_directory(folder, plain) && plain.size() == 2);
    // a link gives its answer a moment later: until then the listing is not whole
    JAGE_CHECK(p::create_directories(shut) && p::write_text(p::join(shut, "c.txt"), "x") && p::create_symlink(p::join(shut, "c.txt"), p::join(folder, "link")));
    p::detail::set_look_fault([](std::string_view path) { return path.ends_with("/folder/link"); });
    const bool moment = p::list_directory(folder, plain);
    p::detail::set_look_fault(nullptr);
    JAGE_CHECK(!moment && plain.size() == 2 && p::list_directory(folder, plain) && plain.size() == 3);
#endif
}

// Bug: a link whose target the user may not look at made the whole folder unreadable, for good.
JAGE_TEST(file, a_link_whose_target_may_not_be_looked_at_is_left_out_with_one_warning) {
#if defined(_WIN32)
    std::printf("    skipped: a folder mode the owner cannot read does not exist on Windows\n");
#else
    const jage::test::TempDir dir("file-listing-shut");
    const std::string folder = dir.child("folder"), shut = dir.child("shut"), link = p::join(folder, "link");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, "a.txt"), "x") && p::create_directories(shut) && p::write_text(p::join(shut, "c.txt"), "x") && p::create_symlink(p::join(shut, "c.txt"), link));
    JAGE_CHECK(p::create_symlink(p::join(dir.path(), "nowhere"), p::join(folder, "none")) && p::set_file_mode(shut, 0));
    static std::vector<std::string> told;
    told.clear();
    void* user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void*) { told.emplace_back(d.message); }, nullptr);
    std::vector<p::FileInfo> plain, all, beneath;
    std::vector<std::string> unseen;
    const bool skipped = p::exists(link);
    const bool listed = p::list_directory(folder, plain, &unseen), named = p::list_directory_all(folder, all), below = p::list_directory_beneath(folder, dir.path(), beneath);
    jage::core::replace_diagnostic_sink(before, user);
    JAGE_CHECK(p::set_file_mode(shut, 0700));
    if (skipped) { std::printf("    skipped: this user reads past the mode of a folder\n"); return; }
    JAGE_CHECK(listed && below && plain.size() == 1 && beneath.size() == 1 && unseen == std::vector<std::string>{"link"});
    // every name is listed with list_directory_all, whatever a link leads to
    JAGE_CHECK(named && all.size() == 3 && all[1].name == "link" && all[1].link);
    for (const std::string& t : told) std::printf("    %s\n", t.c_str());
    JAGE_CHECK(told.size() == 1 && told[0].find("the link " + link + " cannot be looked at") != std::string::npos && told[0].find("allow this program to read the target") != std::string::npos);
    JAGE_CHECK(p::list_directory(folder, plain) && plain.size() == 2);
#endif
}

JAGE_TEST(file, a_folder_that_need_not_be_there_is_empty_when_missing_and_unknown_when_its_listing_breaks_off) {
    const jage::test::TempDir dir("file-listing-if-there");
    JAGE_CHECK(p::create_directories(dir.child("cut")) && p::write_text(dir.child("cut/a.txt"), "x") && p::write_text(dir.child("cut/b.txt"), "x") && p::write_text(dir.child("file"), "x"));
    std::vector<p::FileInfo> out(1);
    JAGE_CHECK(p::list_if_there(dir.child("none"), out) && out.empty());
    JAGE_CHECK(p::list_if_there(dir.child("cut"), out) && out.size() == 2);
    JAGE_CHECK(!p::list_if_there(dir.child("file"), out));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/cut"); });
    const bool cut = p::list_if_there(dir.child("cut"), out), missing = p::list_if_there(dir.child("none"), out);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!cut && missing);
}

// Bug: marks of open file steps that could not be read were taken for none, and a command ran on files that were half changed.
JAGE_TEST(file, a_project_whose_open_steps_cannot_be_read_is_refused) {
    const jage::test::TempDir dir("file-open-steps");
    const std::string game = dir.child("game"), kept = p::join(game, "cache/recovery/kept");
    JAGE_CHECK(p::create_directories(game) && p::unfinished_file_step(game).empty());
    JAGE_CHECK(p::create_directories(p::join(kept, "open")) && p::write_text(p::join(kept, "open/1-1-0001"), "") && p::write_text(p::join(kept, "open/1-1-0002"), "") && p::unfinished_file_step(game).empty());
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/kept/open"); });
    const std::string why = p::unfinished_file_step(game);
    p::detail::set_listing_fault(nullptr);
    std::printf("    %s\n", why.c_str());
    JAGE_CHECK(why.find("kept/open cannot be read to its end") != std::string::npos && why.find(game) != std::string::npos);
}

// Bug: a journal that could not be looked at passed for a step that had changed nothing, and a command ran on files that were half changed.
JAGE_TEST(file, a_project_whose_open_journal_cannot_be_looked_at_is_refused) {
#if defined(_WIN32)
    std::printf("    skipped: made with a link that leads to itself, which only POSIX follows by itself\n");
#else
    const jage::test::TempDir dir("file-open-journal");
    const std::string game = dir.child("game"), kept = p::join(game, "cache/recovery/kept"), entry = p::join(kept, "1-1-0001");
    JAGE_CHECK(p::create_directories(p::join(kept, "open")) && p::write_text(p::join(kept, "open/1-1-0001"), "") && p::unfinished_file_step(game).empty());
    JAGE_CHECK(p::create_directory_link(entry, entry) && !p::exists(p::join(entry, "journal.json")) && p::detail::entry_kind(p::join(entry, "journal.json")) == p::detail::EntryKind::Unknown);
    const std::string why = p::unfinished_file_step(game);
    std::printf("    %s\n", why.c_str());
    JAGE_CHECK(why.find(p::join(entry, "journal.json") + " cannot be read now") != std::string::npos && why.find(game) != std::string::npos);
#endif
}

// Bug (Windows): the removal kept a file another handle held open under its name and left a read-only file, where DeleteFileW freed the name at once.
JAGE_TEST(file, a_held_folder_removes_an_open_and_a_read_only_file_and_frees_their_names_at_once) {
    const jage::test::TempDir dir("file-held-folder");
    JAGE_CHECK(p::create_directories(dir.child("out")) && p::write_text(dir.child("out/open.txt"), "x") && p::write_text(dir.child("out/fixed.txt"), "x"));
    JAGE_CHECK(p::set_read_only(dir.child("out/fixed.txt")) && p::create_directory_link(dir.child("out"), dir.child("link")));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(!held.open(dir.child("link"), error) && error.find("is a link or no folder") != std::string::npos);
    JAGE_CHECK(held.open(dir.child("out"), error) && held.same(dir.child("out")) && held.same(dir.child("link")));
    p::AppendFile other;
    JAGE_CHECK(other.open(dir.child("out/open.txt")));
    jage::test::check(held.remove_below("open.txt", error) && held.remove_below("fixed.txt", error), error.c_str());
    JAGE_CHECK(p::write_text(dir.child("out/open.txt"), "new") && p::write_text(dir.child("out/fixed.txt"), "new"));
    other.close();
}

#if defined(_WIN32)
JAGE_TEST(file, writes_in_a_held_folder_keep_the_volumes_posix_rename) {
    const jage::test::TempDir dir("held-rename");
    const std::string root = p::resolved_path(dir.path());
    const std::string leaf = "Größe Ä.txt";
    const std::string path = p::join(root, leaf);
    const auto before = p::detail::replace_counts().rename_fallbacks;
    JAGE_CHECK(p::write_text(path, "old"));
    const auto plain = p::detail::replace_counts().rename_fallbacks;
    p::HeldFolder held;
    std::string error, text;
    JAGE_CHECK(held.open(root, error));
    const std::uint8_t first[] = {'a'}, second[] = {'b'};
    JAGE_CHECK(held.write_below(leaf, first, error));
    JAGE_CHECK(p::read_text(path, text) && text == "a");
    if (plain == before) JAGE_CHECK(p::detail::replace_counts().rename_fallbacks == plain);
    JAGE_CHECK(p::write_file_below(root, leaf, second, error));
    JAGE_CHECK(p::read_text(path, text) && text == "b");
    if (plain == before) JAGE_CHECK(p::detail::replace_counts().rename_fallbacks == plain);
    const std::string nested = p::join("sub", leaf);
    JAGE_CHECK(held.write_below(nested, first, error));
    JAGE_CHECK(p::write_file_below(root, nested, second, error));
    JAGE_CHECK(p::read_text(p::join(root, nested), text) && text == "b");
}
#endif

// While a WritesThrough lives the file functions write below the held folder through its handle: a folder turned into a link is refused, never followed.
JAGE_TEST(file, writes_below_a_held_folder_go_through_it_and_never_through_a_link) {
    const jage::test::TempDir dir("file-writes-through");
    JAGE_CHECK(p::create_directories(dir.child("out/sub")) && p::create_directories(dir.child("site")) && p::write_text(dir.child("site/a.txt"), "mine"));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    {
        const p::WritesThrough through(held, dir.child("out"));
        JAGE_CHECK(p::create_directories(dir.child("out/new/deep")) && p::write_text(dir.child("out/new/deep/run"), "x") && p::set_executable(dir.child("out/new/deep/run")));
#if !defined(_WIN32)
        JAGE_CHECK((p::file_mode(dir.child("out/new/deep/run")) & 0111u) != 0);
#endif
        bool there = false;
        JAGE_CHECK(!p::create_exclusive(dir.child("out/new/deep/run"), {}, &there) && there);
        JAGE_CHECK(p::rename(dir.child("out/sub"), dir.child("out/sub-moved")) && p::create_directory_link(dir.child("site"), dir.child("out/sub")));
        JAGE_CHECK(!p::write_text(dir.child("out/sub/a.txt"), "theirs") && !p::create_directories(dir.child("out/sub/inner")) && !p::remove_file(dir.child("out/sub/a.txt")));
        JAGE_CHECK(p::remove_directory(dir.child("out/sub")) && !p::is_link(dir.child("out/sub")) && p::remove_directory(dir.child("out/new")) && !p::exists(dir.child("out/new")));
    }
    std::string text;
    JAGE_CHECK(p::read_text(dir.child("site/a.txt"), text) && text == "mine" && !p::exists(dir.child("site/inner")));
    JAGE_CHECK(p::create_directory_link(dir.child("site"), dir.child("out/sub")) && p::write_text(dir.child("out/sub/b.txt"), "by path") && p::exists(dir.child("site/b.txt")));
}

namespace {
// A write held at its pause until the scope's end is seen or 300 ms pass.
struct Race {
    std::mutex mutex;
    std::condition_variable changed;
    bool paused = false, ended = false, ended_at_resume = false;
};
void race_pause(void* user, std::string_view path) {
    Race& r = *static_cast<Race*>(user);
    if (!path.ends_with("/a.txt")) return;
    std::unique_lock lock(r.mutex);
    r.paused = true;
    r.changed.notify_all();
    r.changed.wait_for(lock, std::chrono::milliseconds(300), [&] { return r.ended; });
    r.ended_at_resume = r.ended;
}
}  // namespace

// Bug: a routed write used the held folder after the route's lock was gone, so a build returning meanwhile left it a closed folder.
JAGE_TEST(file, a_write_through_a_held_folder_ends_before_its_scope_does) {
    const jage::test::TempDir dir("file-writes-race");
    JAGE_CHECK(p::create_directories(dir.child("out")));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    std::optional<p::WritesThrough> through(std::in_place, held, dir.child("out"));
    Race race;
    p::detail::set_write_pause(race_pause, &race);
    bool written = false;
    std::thread writer([&] { written = p::write_text(dir.child("out/a.txt"), "x"); });
    {
        std::unique_lock lock(race.mutex);
        JAGE_CHECK(race.changed.wait_for(lock, std::chrono::seconds(10), [&] { return race.paused; }));
    }
    std::thread ender([&] {
        through.reset();
        held.close();
        const std::lock_guard lock(race.mutex);
        race.ended = true;
        race.changed.notify_all();
    });
    writer.join();
    ender.join();
    p::detail::set_write_pause(nullptr, nullptr);
    JAGE_CHECK(race.paused && !race.ended_at_resume && written && race.ended && p::exists(dir.child("out/a.txt")));
}

// Bug: a tree below a held folder with a read-only or an unreadable folder in it stayed, where remove_directory opens such folders to their owner.
JAGE_TEST(file, a_tree_below_a_held_folder_goes_with_its_read_only_and_unreadable_folders) {
    const jage::test::TempDir dir("file-writes-tree");
    JAGE_CHECK(p::create_directories(dir.child("out/tree/fixed")) && p::create_directories(dir.child("out/tree/closed")));
    JAGE_CHECK(p::write_text(dir.child("out/tree/fixed/a.txt"), "x") && p::write_text(dir.child("out/tree/closed/b.txt"), "x"));
    JAGE_CHECK(p::set_file_mode(dir.child("out/tree/fixed"), 0500) && p::set_file_mode(dir.child("out/tree/closed"), 0));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    const p::WritesThrough through(held, dir.child("out"));
    JAGE_CHECK(p::remove_directory(dir.child("out/tree")) && !p::exists(dir.child("out/tree")));
}

// Bug: a copy through a held folder read the whole file and wrote it anew, so it never cloned; it clones where the volume does and keeps the mode.
JAGE_TEST(file, a_copy_through_a_held_folder_clones_and_keeps_the_mode) {
    const jage::test::TempDir dir("file-writes-copy");
    const std::vector<std::uint8_t> bytes(std::size_t{4} << 20, 7);
    JAGE_CHECK(p::create_directories(dir.child("out/bin")) && p::write_file(dir.child("tool"), bytes) && p::set_file_mode(dir.child("tool"), 0755));
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    const p::WritesThrough through(held, dir.child("out"));
    bool cloned = false;
    JAGE_CHECK(p::copy_file(dir.child("tool"), dir.child("out/bin/tool"), &cloned) && (cloned || !p::clones_files(dir.child("out"))));
    std::vector<std::uint8_t> copied;
    JAGE_CHECK(p::read_file(dir.child("out/bin/tool"), copied) && copied == bytes && !p::copy_file(dir.child("tool"), dir.child("out/bin/tool")));
#if !defined(_WIN32)
    JAGE_CHECK((p::file_mode(dir.child("out/bin/tool")) & 0777u) == 0755u);
#endif
}

#if !defined(_WIN32)
// Bug: a copy kept the source's setuid and setgid bits, so a tool copied into --out ran as the source's owner.
JAGE_TEST(file, a_copy_drops_the_setuid_and_setgid_bits) {
    const jage::test::TempDir dir("file-copy-setuid");
    JAGE_CHECK(p::create_directories(dir.child("out")) && p::write_text(dir.child("tool"), "run") && p::set_file_mode(dir.child("tool"), 06755));
    JAGE_CHECK((p::file_mode(dir.child("tool")) & 04000u) != 0);
    JAGE_CHECK(p::copy_file(dir.child("tool"), dir.child("by-path")) && p::file_mode(dir.child("by-path")) == 0755u);
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    const p::WritesThrough through(held, dir.child("out"));
    JAGE_CHECK(p::copy_file(dir.child("tool"), dir.child("out/tool")) && p::file_mode(dir.child("out/tool")) == 0755u);
}
#endif

#if defined(__APPLE__)
// Bug: a clone of a locked file was locked too: the editor's kept copies stayed for good and a copy into a held folder failed half way.
JAGE_TEST(file, a_copy_of_a_locked_file_is_free) {
    const jage::test::TempDir dir("file-copy-locked");
    const std::string locked = dir.child("locked"), path = dir.child("by-path"), below = dir.child("out/below");
    JAGE_CHECK(p::create_directories(dir.child("out")) && p::write_text(locked, "text") && ::chflags(locked.c_str(), UF_IMMUTABLE | UF_HIDDEN) == 0);
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(held.open(dir.child("out"), error));
    {
        const p::WritesThrough through(held, dir.child("out"));
        JAGE_CHECK(p::copy_file(locked, path) && p::copy_file(locked, below));
    }
    for (const std::string& copy : {path, below}) {
        struct ::stat st{};
        JAGE_CHECK(::lstat(copy.c_str(), &st) == 0 && (st.st_flags & (UF_IMMUTABLE | UF_APPEND)) == 0);
        JAGE_CHECK(p::write_text(copy, "other") && p::remove_file(copy));
        (void)::chflags(copy.c_str(), 0);
    }
    struct ::stat st{};
    JAGE_CHECK(::lstat(locked.c_str(), &st) == 0 && (st.st_flags & UF_IMMUTABLE) != 0 && ::chflags(locked.c_str(), 0) == 0);
}
#endif

// Bug: a relative spelling matched the same spelling after a change of the working folder, so a write into another folder went to the held one.
JAGE_TEST(file, a_relative_spelling_routes_the_folder_it_named_when_the_scope_began) {
    const jage::test::TempDir dir("file-writes-relative");
    JAGE_CHECK(p::create_directories(dir.child("a/out")) && p::create_directories(dir.child("b/out")));
    const std::string was = p::current_directory();
    p::HeldFolder held;
    std::string error;
    JAGE_CHECK(p::set_current_directory(dir.child("a")) && held.open(dir.child("a/out"), error));
    {
        const p::WritesThrough through(held, "out");
        JAGE_CHECK(p::write_text("out/one.txt", "a") && p::set_current_directory(dir.child("b")) && p::write_text("out/two.txt", "b"));
    }
    JAGE_CHECK(p::set_current_directory(was));
    JAGE_CHECK(p::exists(dir.child("a/out/one.txt")) && p::exists(dir.child("b/out/two.txt")) && !p::exists(dir.child("a/out/two.txt")));
}

// Only a reparse point that names another file is a link: a cloud placeholder's folder is walked as a folder.
JAGE_TEST(file, a_reparse_tag_is_a_link_only_when_it_names_another_file) {
    for (const std::uint32_t link : {0xA000000Cu, 0xA0000003u, 0xA000001Du}) JAGE_CHECK(p::detail::reparse_tag_names_another(link));  // symlink, mount point, WSL symlink
    for (const std::uint32_t data : {0x9000001Au, 0x9000601Au, 0x80000021u, 0x80000017u, 0x80000013u, 0x8000001Bu, 0x80000023u})  // cloud, cloud 6, OneDrive, WOF, dedup, app link, AF_UNIX
        JAGE_CHECK(!p::detail::reparse_tag_names_another(data));
}

// On Windows APPDATA and LOCALAPPDATA move the user folders, in forward-slash form and only when absolute; elsewhere HOME does.
JAGE_TEST(file, the_windows_user_folders_follow_appdata_and_localappdata_when_absolute) {
#if defined(_WIN32)
    std::string saved_data, saved_cache, saved_override, saved_root;
    const bool had_data = p::get_env("APPDATA", saved_data), had_cache = p::get_env("LOCALAPPDATA", saved_cache), had_override = p::get_env("JAGE_USER_CACHE_DIR", saved_override);
    const bool had_root = p::get_env("JAGE_USER_DATA_DIR", saved_root);
    (void)p::unset_env("APPDATA");
    (void)p::unset_env("LOCALAPPDATA");
    (void)p::unset_env("JAGE_USER_CACHE_DIR");
    (void)p::unset_env("JAGE_USER_DATA_DIR");
    const std::string known_data = p::user_data_directory("jage-env-test"), known_cache = p::user_cache_directory("jage-env-test");
    const jage::test::TempDir root_tmp_2("env-folders", false);
    const std::string& root = root_tmp_2.path();
    std::string back = root;
    for (char& c : back) if (c == '/') c = '\\';
    JAGE_CHECK(p::set_env("APPDATA", back + "\\roaming") && p::set_env("LOCALAPPDATA", back + "\\local\\"));
    const std::string data = p::user_data_directory("jage-env-test"), cache = p::user_cache_directory("jage-env-test");
    JAGE_CHECK(p::set_env("APPDATA", "relative\\roaming") && p::set_env("LOCALAPPDATA", "relative\\local"));
    const std::string relative_data = p::user_data_directory("jage-env-test"), relative_cache = p::user_cache_directory("jage-env-test");
    JAGE_CHECK(p::set_env("APPDATA", "\\\\?\\" + back + "\\prefixed") && p::set_env("LOCALAPPDATA", "\\\\.\\" + back + "\\device"));
    const std::string prefixed_data = p::user_data_directory("jage-env-test"), device_cache = p::user_cache_directory("jage-env-test");
    JAGE_CHECK(p::set_env("APPDATA", "\\\\?\\UNC\\localhost\\jage-no-share\\unc"));
    const std::string unc_data = p::user_data_directory("jage-env-test");  // no share there: the folder is only named
    JAGE_CHECK(p::set_env("APPDATA", "") && p::set_env("LOCALAPPDATA", ""));
    const std::string empty_data = p::user_data_directory("jage-env-test"), empty_cache = p::user_cache_directory("jage-env-test");
    JAGE_CHECK(had_data ? p::set_env("APPDATA", saved_data) : p::unset_env("APPDATA"));
    JAGE_CHECK(had_cache ? p::set_env("LOCALAPPDATA", saved_cache) : p::unset_env("LOCALAPPDATA"));
    JAGE_CHECK(had_override ? p::set_env("JAGE_USER_CACHE_DIR", saved_override) : p::unset_env("JAGE_USER_CACHE_DIR"));
    JAGE_CHECK(had_root ? p::set_env("JAGE_USER_DATA_DIR", saved_root) : p::unset_env("JAGE_USER_DATA_DIR"));
    std::printf("    known %s, %s; with backslash values %s, %s; relative %s; empty %s\n", known_data.c_str(), known_cache.c_str(), data.c_str(), cache.c_str(),
                relative_data == known_data && relative_cache == known_cache ? "the known folders" : relative_data.c_str(), empty_data == known_data && empty_cache == known_cache ? "the known folders" : empty_data.c_str());
    JAGE_CHECK(known_data.find('\\') == std::string::npos && known_cache.find('\\') == std::string::npos);
    JAGE_CHECK(data == root + "/roaming/jage-env-test" && cache == root + "/local/jage-env-test/cache" && !p::exists(data) && p::is_directory(cache));
    JAGE_CHECK(relative_data == known_data && relative_cache == known_cache && empty_data == known_data && empty_cache == known_cache);
    JAGE_CHECK(prefixed_data == root + "/prefixed/jage-env-test" && !p::exists(prefixed_data) && device_cache == known_cache && unc_data == "//localhost/jage-no-share/unc/jage-env-test");
    JAGE_CHECK(p::remove_directory(root) && p::remove_directory(std::string(p::parent_path(known_cache))));
#else
    std::printf("    not Windows: HOME and the XDG variables place these folders\n");
#endif
}

// JAGE_USER_CACHE_DIR redirects user_cache_directory when absolute and non-device; relative and empty values fall back to default.
JAGE_TEST(file, user_cache_directory_honours_absolute_jage_user_cache_dir_override) {
    std::string saved;
    const bool had = p::get_env("JAGE_USER_CACHE_DIR", saved);
    (void)p::unset_env("JAGE_USER_CACHE_DIR");
    const std::string def_dir = p::user_cache_directory("jage-override-test");
    const jage::test::TempDir root_tmp("user-cache-override", false);
    const std::string root = p::normalize(root_tmp.path());
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", root));
    const std::string moved = p::user_cache_directory("jage-override-test");
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", "relative/cache/path"));
    const std::string rel = p::user_cache_directory("jage-override-test");
    JAGE_CHECK(p::set_env("JAGE_USER_CACHE_DIR", ""));
    const std::string empty = p::user_cache_directory("jage-override-test");
    JAGE_CHECK(had ? p::set_env("JAGE_USER_CACHE_DIR", saved) : p::unset_env("JAGE_USER_CACHE_DIR"));
    JAGE_CHECK(moved == p::join(root, "jage-override-test") && p::is_directory(moved));
    JAGE_CHECK(rel == def_dir && empty == def_dir);
    (void)p::remove_directory(def_dir);
}

// JAGE_USER_DATA_DIR names a process's user data root on every platform when absolute; relative and empty values leave the system's.
JAGE_TEST(file, jage_user_data_dir_names_the_user_data_root_when_absolute) {
    std::string saved;
    const bool had = p::get_env("JAGE_USER_DATA_DIR", saved);
    (void)p::unset_env("JAGE_USER_DATA_DIR");
    const std::string def_data = p::user_data_directory("jage-data-root-test"), def_local = p::user_local_data_directory("jage-data-root-test");
    const jage::test::TempDir root_tmp("user-data-root", false);
    const std::string root = p::normalize(root_tmp.path());
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", root));
    const std::string data = p::user_data_directory("jage-data-root-test"), local = p::user_local_data_directory("jage-data-root-test");
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", "relative/data/path"));
    std::vector<std::string> warned;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning) static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    }, &warned);
    const std::string rel = p::user_data_directory("jage-data-root-test");
    (void)p::user_data_directory("jage-data-root-test");
    jage::test::install_sink();
    JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", ""));
    const std::string empty = p::user_data_directory("jage-data-root-test"), empty_local = p::user_local_data_directory("jage-data-root-test");
    JAGE_CHECK(had ? p::set_env("JAGE_USER_DATA_DIR", saved) : p::unset_env("JAGE_USER_DATA_DIR"));
    std::printf("    with the variable %s and %s; relative and empty: %s\n", data.c_str(), local.c_str(), rel == def_data && empty == def_data ? "the system's" : rel.c_str());
    JAGE_CHECK(data == p::join(root, "jage-data-root-test") && local == data && !p::exists(data));  // a name makes no folder
    JAGE_CHECK(rel == def_data && empty == def_data && empty_local == def_local);
    JAGE_CHECK(warned.size() == 1 && warned[0] == "JAGE_USER_DATA_DIR is relative/data/path, not an absolute folder: the user data stays in the system's folder");
}

#if defined(_WIN32)
static std::wstring wide_path(const std::string& s) {
    std::wstring w(s.size(), L'\0');
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), static_cast<int>(w.size()));
    w.resize(static_cast<std::size_t>(n > 0 ? n : 0));
    return w;
}
#endif

// read_file_below follows no link below its root and reads a file of one name within its bound; a failed read_text keeps the open's Windows error.
JAGE_TEST(file, a_read_below_a_root_follows_no_link_and_a_failed_read_keeps_its_windows_error) {
    const jage::test::TempDir tmp("read-below", false);
    const std::string& root = tmp.path();
    const jage::test::TempDir outside_tmp("read-below-outside", false);
    const std::string& outside = outside_tmp.path();
    JAGE_CHECK(p::create_directories(p::join(root, "a/b")) && p::write_text(p::join(root, "a/b/f"), "inside\n"));
    JAGE_CHECK(p::create_directories(p::join(outside, "b")) && p::write_text(p::join(outside, "b/f"), "outside\n"));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file_below(root, "a/b/f", 64, bytes) && std::string(bytes.begin(), bytes.end()) == "inside\n");
    JAGE_CHECK(!p::read_file_below(root, "a/b/f", 3, bytes) && bytes.empty());
    JAGE_CHECK(!p::read_file_below(root, "a/b/missing", 64, bytes) && !p::read_file_below(root, "a/../a/b/f", 64, bytes) && !p::read_file_below(root, "a/b", 64, bytes));
    // a folder on the way that is a link (a junction on Windows) is refused, though the file behind it reads
    JAGE_CHECK(p::create_directory_link(outside, p::join(root, "c")));
    JAGE_CHECK(!p::read_file_below(root, "c/b/f", 64, bytes) && bytes.empty());
#if defined(_WIN32)
    JAGE_CHECK(::CreateHardLinkW(wide_path(p::join(root, "a/b/g")).c_str(), wide_path(p::join(root, "a/b/f")).c_str(), nullptr) != 0);
    std::string text;
    JAGE_CHECK(!p::read_text(p::join(root, "a/b/no-such-file"), text));
    const DWORD error = ::GetLastError();
    std::printf("    read_text of a missing file: Windows error %lu\n", static_cast<unsigned long>(error));
    JAGE_CHECK(error == ERROR_FILE_NOT_FOUND);
#else
    JAGE_CHECK(::symlink(p::join(outside, "b/f").c_str(), p::join(root, "a/b/l").c_str()) == 0 && !p::read_file_below(root, "a/b/l", 64, bytes));
    JAGE_CHECK(::link(p::join(root, "a/b/f").c_str(), p::join(root, "a/b/g").c_str()) == 0);
#endif
    // a file of a second name is refused under either name
    JAGE_CHECK(!p::read_file_below(root, "a/b/f", 64, bytes) && !p::read_file_below(root, "a/b/g", 64, bytes));
    JAGE_CHECK(p::remove_link(p::join(root, "c")) && p::exists(p::join(outside, "b/f")));
}

#if defined(_WIN32)
// Bug: while a scanner had one file of a recovery copy open, the rename of its folder was refused and the whole copy given up
JAGE_TEST(file, a_folder_is_renamed_once_its_open_file_is_closed) {
    const jage::test::TempDir dir("rename-open-folder", false);
    const std::string from = p::join(dir.path(), "copy.partial"), to = p::join(dir.path(), "copy"), file = p::join(from, "a.json");
    JAGE_CHECK(p::create_directories(from) && p::write_text(file, "{}"));
    const HANDLE held = ::CreateFileW(wide_path(file).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    JAGE_CHECK(held != INVALID_HANDLE_VALUE);
    std::thread scanner([held] { p::sleep_ns(200'000'000); ::CloseHandle(held); });
    std::string why;
    const bool renamed = p::rename(from, to, &why);
    scanner.join();
    if (!renamed) std::printf("    %s\n", why.c_str());
    JAGE_CHECK(renamed && p::exists(p::join(to, "a.json")) && !p::exists(from));
}
#endif

// Every file call takes a path beyond MAX_PATH on Windows too (an engine's .NET SDK unpacked below a user's temp folder).
JAGE_TEST(file, a_path_beyond_300_characters_writes_reads_renames_links_and_removes) {
    const jage::test::TempDir dir_tmp_3("long-path", false);
    const std::string& dir = dir_tmp_3.path();
    std::string deep = dir;
    for (int i = 0; i < 6; ++i) deep = p::join(deep, "a-folder-name-of-fifty-characters-to-pass-max-path-" + std::to_string(i));
    const std::string f = p::join(deep, "a.txt"), g = p::join(deep, "b.txt");
    JAGE_CHECK(f.size() > 300 && p::create_directories(deep) && p::is_directory(deep));
    JAGE_CHECK(p::write_text(f, "long\n") && p::exists(f));
    std::string text;
    p::FileInfo info;
    JAGE_CHECK(p::read_text(f, text) && text == "long\n" && p::stat(f, info) && info.size == 5);
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(deep, entries) && entries.size() == 1 && entries[0].name == "a.txt");
    p::MappedFile m;
    JAGE_CHECK(m.open(f) && m.bytes().size() == 5);
    m.close();
    p::AppendFile a;
    JAGE_CHECK(a.open(f) && a.write("more\n") && a.sync());
    a.close();
    JAGE_CHECK(p::rename(f, g) && !p::exists(f) && p::read_text(g, text) && text == "long\nmore\n");
    const std::array<std::uint8_t, 1> one{7};
    JAGE_CHECK(p::create_exclusive(f, one) && p::remove_file(f) && !p::exists(f));
    JAGE_CHECK(!p::canonical_path(g).empty());
    const std::string link = p::join(deep, "current");
    const bool linked = p::create_directory_link(deep, link);
#if defined(_WIN32)
    const unsigned long link_error = linked ? 0ul : ::GetLastError();
    if (link_error == ERROR_PRIVILEGE_NOT_HELD) {
        std::printf("skipped: the link checks, this token may not set a junction (Windows error %lu)\n", link_error);
    } else {
        if (!linked) std::printf("    the junction was not set (Windows error %lu)\n", link_error);
        JAGE_CHECK(linked);
    }
#else
    JAGE_CHECK(linked);
#endif
    if (linked) {
        std::string stored;
        JAGE_CHECK(p::is_link(link) && p::read_directory_link(link, stored) && p::normalize(stored) == p::normalize(deep));
        const bool read_through = p::read_text(p::join(link, "b.txt"), text);
        bool skipped = false;
#if defined(_WIN32)
        // a standard user's junction that RedirectionGuard does not follow: only the read through it is left out, with its reason
        constexpr DWORD kUntrustedMountPoint = 448;
        const DWORD walk_error = read_through ? static_cast<DWORD>(ERROR_SUCCESS) : ::GetLastError();
        if (!read_through) std::printf("    reading through the junction failed: Windows error %lu\n", static_cast<unsigned long>(walk_error));
        skipped = !read_through && walk_error == kUntrustedMountPoint;
        if (skipped) std::printf("    skipped: the read through the junction, Windows error 448 (an untrusted mount point: this session does not follow junctions a standard user made)\n");
#endif
        if (!skipped) {
            JAGE_CHECK(read_through && text == "long\nmore\n");
            const std::string through = p::resolved_path(link), real = p::resolved_path(deep);
            if (through != real) std::printf("    the junction resolves to \"%s\", the folder to \"%s\"\n", through.c_str(), real.c_str());
            JAGE_CHECK(through == real);
        }
        JAGE_CHECK(p::remove_link(link) && !p::exists(link));
    }
    JAGE_CHECK(p::remove_directory(dir) && !p::exists(dir));
}

namespace {

// A tree of fixed files; `in_place` hands its bytes out as a view, as an APK's stored entry does.
struct FixedTree final : p::MountedTree, std::enable_shared_from_this<FixedTree> {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    bool in_place = false;
    const std::vector<std::uint8_t>* find(std::string_view r) const {
        for (const auto& [name, bytes] : files) if (name == r) return &bytes;
        return nullptr;
    }
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override { const auto* b = find(r); if (b != nullptr) out = *b; return b != nullptr; }
    bool stat(std::string_view r, p::FileInfo& out) const override { const auto* b = find(r); out = p::FileInfo{}; if (b != nullptr) out.size = b->size(); return b != nullptr || r.empty(); }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
    bool map(std::string_view r, std::span<const std::uint8_t>& bytes, std::shared_ptr<const void>& keep) const override {
        const auto* b = find(r);
        if (!in_place || b == nullptr) return false;
        bytes = *b;
        keep = shared_from_this();
        return true;
    }
    mutable std::vector<std::span<const std::uint8_t>> ahead;  // what MappedFile::read_ahead handed on
    void read_ahead(std::span<const std::uint8_t> bytes) const noexcept override { ahead.push_back(bytes); }
};

std::vector<std::uint8_t> bytes_of(std::string_view s) { return {s.begin(), s.end()}; }

}  // namespace

#if defined(__linux__)
// Bug: the kernel cut one hint for a large range to the device's read-ahead window, so most of the range was never read ahead.
JAGE_TEST(file, a_large_range_asked_for_ahead_is_read_whole) {
    const jage::test::TempDir dir("platform-read-ahead");
    const std::string path = p::join(dir.path(), "large.bin");
    JAGE_CHECK(p::write_file(path, std::vector<std::uint8_t>(std::size_t{8} << 20, 0x5a)));
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    JAGE_CHECK(fd >= 0 && ::fsync(fd) == 0 && ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0);
    p::MappedFile file;
    JAGE_CHECK(file.open(path));
    std::vector<unsigned char> there(file.bytes().size() / static_cast<std::size_t>(::sysconf(_SC_PAGESIZE)));
    const auto pages = [&] {
        const bool told = ::mincore(const_cast<std::uint8_t*>(file.bytes().data()), file.bytes().size(), there.data()) == 0;
        return told ? static_cast<std::size_t>(std::ranges::count_if(there, [](unsigned char page) { return (page & 1) != 0; })) : 0;
    };
    const std::size_t before = pages();
    file.read_ahead();
    for (const jage::test::HangDeadline wait(30); pages() < there.size() && wait.open();) p::sleep_ns(1'000'000);
    std::printf("    %zu of %zu pages in the file cache before, %zu after\n", before, there.size(), pages());
    JAGE_CHECK(!there.empty() && pages() == there.size());
    ::close(fd);
}
#endif

// Acceptance: a tree mounted inside another answers below its root (an APK's packs below its assets), and a mounted file maps.
JAGE_TEST(file, the_deepest_mount_answers_and_a_mounted_file_maps_in_place_or_as_a_copy) {
    const jage::test::TempDir root_base("platform-nested-mount", false);
    const std::string root = root_base.child("apk");
    auto outer = std::make_shared<FixedTree>();
    outer->files = {{"content/a.txt", bytes_of("outer")}, {"b.txt", bytes_of("bee")}};
    auto inner = std::make_shared<FixedTree>();
    inner->files = {{"a.txt", bytes_of("inner")}};
    inner->in_place = true;
    p::mount(root, outer);
    p::mount(p::join(root, "content"), inner);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root, "content/a.txt"), text) && text == "inner");
    JAGE_CHECK(p::read_text(p::join(root, "b.txt"), text) && text == "bee");
    JAGE_CHECK(p::read_only_root(p::join(root, "content/a.txt")) == p::normalize(p::join(root, "content")) && p::read_only_root(p::join(root, "b.txt")) == p::normalize(root));
    {
        p::MappedFile in_place, copy;
        JAGE_CHECK(in_place.open(p::join(root, "content/a.txt")) && in_place.bytes().data() == inner->files[0].second.data() && in_place.bytes().size() == 5);
        JAGE_CHECK(copy.open(p::join(root, "b.txt")) && copy.bytes().data() != outer->files[1].second.data() && std::string(copy.bytes().begin(), copy.bytes().end()) == "bee");
        p::MappedFile moved = std::move(in_place);
        JAGE_CHECK(!in_place.is_open() && moved.is_open() && moved.bytes()[0] == 'i');
        // a range asked for ahead reaches the tree that maps the file, cut at its end; a copy, a closed file and a range past the end ask for nothing
        moved.read_ahead(1, 2);
        moved.read_ahead(3);
        moved.read_ahead(5, 1);
        copy.read_ahead();
        in_place.read_ahead();
        const std::uint8_t* const at = inner->files[0].second.data();
        JAGE_CHECK(inner->ahead.size() == 2 && outer->ahead.empty() && inner->ahead[0].data() == at + 1 && inner->ahead[0].size() == 2 && inner->ahead[1].data() == at + 3 && inner->ahead[1].size() == 2);
        p::unmount(p::join(root, "content"));
        inner.reset();
        JAGE_CHECK(moved.bytes()[4] == 'r');  // the view keeps its tree alive past the unmount
    }
    JAGE_CHECK(p::read_text(p::join(root, "content/a.txt"), text) && text == "outer");
    p::unmount(root);
    JAGE_CHECK(p::read_only_root(p::join(root, "b.txt")).empty());
}

namespace {
struct NotedTree final : p::MountedTree {
    std::string note;
    bool read(std::string_view, std::vector<std::uint8_t>&) const override { return false; }
    bool stat(std::string_view r, p::FileInfo& out) const override { out = p::FileInfo{}; out.directory = true; return r.empty(); }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
    std::string miss_note() const override { return note; }
};
}  // namespace

// Acceptance (manual 04, "Mount revisions"): a tree that grows runs the watchers below its roots on the growing thread, then raises its revision, before grew returns.
JAGE_TEST(file, a_growing_tree_raises_its_revision_and_runs_the_watchers_below_its_root) {
    const jage::test::TempDir base("platform-mount-revision", false);
    const std::string root = base.child("game"), other = base.child("other");
    auto tree = std::make_shared<NotedTree>();
    tree->note = "the encrypted pack story is locked";
    JAGE_CHECK(p::mount_revision(p::join(root, "a.txt")) == 0 && p::mount_miss_note(p::join(root, "a.txt")).empty());
    p::mount(root, tree);
    JAGE_CHECK(p::mount_revision(p::join(root, "a.txt")) == 0 && p::mount_miss_note(p::join(root, "a.txt")) == tree->note);
    JAGE_CHECK(p::mount_miss_note(p::join(other, "a.txt")).empty());
    int below = 0, beside = 0;
    std::uint64_t seen = 0;
    p::MountWatch watch = p::watch_mount(p::join(root, "assets"), [&] { ++below; seen = p::mount_revision(root); });
    p::MountWatch elsewhere = p::watch_mount(other, [&] { ++beside; });
    tree->grew();
    JAGE_CHECK(below == 1 && beside == 0 && seen == 0 && tree->revision() == 1 && p::mount_revision(p::join(root, "x/y")) == 1);
    p::MountWatch moved = std::move(watch);
    JAGE_CHECK(!watch && moved);
    tree->grew();
    JAGE_CHECK(below == 2 && seen == 1 && tree->revision() == 2);
    moved.reset();
    JAGE_CHECK(!moved);
    moved.reset();
    tree->grew();
    JAGE_CHECK(below == 2 && tree->revision() == 3);
    p::unmount(root);
    JAGE_CHECK(p::mount_revision(p::join(root, "a.txt")) == 0);
}

JAGE_TEST(file, beneath_a_mount_stats_lists_and_containment_see_the_underlying_tree) {
    const jage::test::TempDir temp("platform-beneath", false);
    JAGE_CHECK(p::create_directories(temp.path()));
    const std::string root = p::resolved_path(temp.path());
    const std::string file = p::join(root, "file.txt");
    JAGE_CHECK(p::write_text(file, "underlying"));
    auto tree = std::make_shared<FixedTree>();
    tree->files = {{"file.txt", bytes_of("view")}};
    p::mount(root, tree);
    p::FileInfo info;
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::stat(file, info) && info.size == 4);
    JAGE_CHECK(p::stat_beneath(file, root, info) && info.size == 10);
    JAGE_CHECK(p::list_directory_beneath(root, root, files));
    JAGE_CHECK(files.size() == 1 && files.front().size == 10);
    {
        const p::detail::BeneathMountScope beneath(root);
        std::string full, error;
        JAGE_CHECK(p::path_inside(root, "file.txt", full, error));
        JAGE_CHECK(p::stat(full, info) && info.size == 10);
    }
    JAGE_CHECK(p::stat(file, info) && info.size == 4);
    p::unmount(root);
}

// Acceptance: a write below a read-only mount fails with a warning that names the mount.
JAGE_TEST(file, a_write_below_a_mount_fails_naming_the_read_only_mount) {
    const jage::test::TempDir root_base("platform-mount-write", false);
    const std::string root = p::normalize(root_base.child("android_asset"));
    p::mount(root, std::make_shared<FixedTree>());
    struct Seen { std::vector<std::string> warnings; } seen;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning) static_cast<Seen*>(user)->warnings.emplace_back(d.message);
    }, &seen);
    const std::string save = p::join(root, "saves/slot1.json");
    p::AppendFile log;
    p::FileLock lock;
    JAGE_CHECK(!p::write_text(save, "{}") && p::write_failure(save) == "it lies below " + root + ", a read-only mount" && !p::create_directories(p::join(root, "saves")) && !log.open(p::join(root, "player.log")) && !lock.acquire(p::join(root, "lock")));
    JAGE_CHECK(!p::remove_file(p::join(root, "b.txt")) && !p::rename(p::join(root, "b.txt"), p::join(root, "c.txt")));
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    p::unmount(root);
    JAGE_CHECK(seen.warnings.size() == 6);
    JAGE_CHECK(!seen.warnings.empty() && seen.warnings[0] == "cannot write " + save + ": it lies below " + root + ", a read-only mount");
    for (const std::string& w : seen.warnings) JAGE_CHECK(w.find(root + ", a read-only mount") != std::string::npos);
}

// Bug: a write that failed on a full disk said "cannot write <path>" and never why.
JAGE_TEST(file, a_write_a_full_disk_refuses_names_the_full_disk) {
    const jage::test::TempDir dir("platform-full-disk");
    const std::string folder = dir.child("out"), taken = p::join(folder, "taken");  // a folder with a file at the name, so each write fails
    JAGE_CHECK(p::create_directories(taken) && p::write_text(p::join(taken, "a.txt"), "x"));
    struct Seen { std::vector<std::string> errors; } seen;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Error) static_cast<Seen*>(user)->errors.emplace_back(d.message);
    }, &seen);
    p::HeldFolder held;
    std::string why, below, inside;
    JAGE_CHECK(held.open(folder, why));
    p::detail::set_free_disk_bytes(300'000);
    JAGE_CHECK(!p::write_text(taken, "{}") && !p::write_file_below(folder, "taken", bytes_of("{}"), below) && !held.write_below("taken", bytes_of("{}"), inside));
    JAGE_CHECK(p::write_text(p::join(folder, "fits.txt"), "x"));
    p::detail::set_free_disk_bytes(std::int64_t{1} << 40);
    std::string roomy;
    JAGE_CHECK(!p::write_text(taken, "{}") && !p::write_file_below(folder, "taken", bytes_of("{}"), roomy));
    p::detail::set_free_disk_bytes(-1);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    if (below.empty() || seen.errors.empty()) std::printf("    %s | %zu errors\n", below.c_str(), seen.errors.size());
    const std::string full = "cannot write " + taken + ": its disk is full, 0.3 MB free";
    JAGE_CHECK(seen.errors == std::vector<std::string>{full} && below == full && inside.ends_with("taken: its disk is full, 0.3 MB free"));
    JAGE_CHECK(roomy == "cannot write " + taken);
}

JAGE_TEST(file, a_canonical_path_names_an_existing_file_one_way_and_a_missing_one_not_at_all) {
    const jage::test::TempDir root_tmp("platform-canonical");
    const std::string dir = root_tmp.child("real");
    JAGE_CHECK(p::create_directories(p::join(dir, "sub")));
    JAGE_CHECK(p::write_text(p::join(dir, "sub/a.txt"), "x"));
    const std::string direct = p::canonical_path(p::join(dir, "sub/a.txt"));
    JAGE_CHECK(!direct.empty() && p::canonical_path(p::join(dir, "sub/../sub/./a.txt")) == direct);
    JAGE_CHECK(p::canonical_path(p::join(dir, "missing.txt")).empty() && p::canonical_path(p::join(dir, "sub/a.txt/b")).empty());
#if !defined(_WIN32)
    const std::string link = root_tmp.child("link");  // a link outside the folder, so the recursive remove never follows it
    JAGE_CHECK(::symlink(dir.c_str(), link.c_str()) == 0);
    JAGE_CHECK(p::canonical_path(p::join(link, "sub/a.txt")) == direct);
    JAGE_CHECK(::unlink(link.c_str()) == 0);
#endif
    JAGE_CHECK(p::remove_directory(dir));
}

JAGE_TEST(file, a_bounded_read_a_private_file_and_a_private_folder_keep_their_limits) {
    const jage::test::TempDir dir_tmp_5("platform-private", false);
    const std::string& dir = dir_tmp_5.path();
    JAGE_CHECK(p::create_directories(dir));
    // a file over the bound is refused before it is read
    const std::string big = p::join(dir, "big.bin");
    JAGE_CHECK(p::write_text(big, std::string(4096, 'x')));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(!p::read_file_bounded(big, 4095, bytes) && p::read_file_bounded(big, 4096, bytes) && bytes.size() == 4096);
    // a private file is made new, never over a file that is there
    const std::string secret = p::join(dir, "secret.txt");
    const std::string text = "s3cret\n";
    const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    JAGE_CHECK(p::create_private(secret, data) && !p::create_private(secret, data) && !p::create_private(big, data));
    std::string back;
    JAGE_CHECK(p::read_text(secret, back) && back == text);
    // a private folder, and a wider one that is there narrowed
    const std::string folder = p::join(dir, "home/state"), wide = p::join(dir, "wide");
    JAGE_CHECK(p::create_private_directories(folder) && p::create_directories(wide) && p::create_private_directories(wide) && p::is_owner_only(wide));
#if !defined(_WIN32)
    struct stat st{};
    JAGE_CHECK(::stat(secret.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    JAGE_CHECK(::stat(folder.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700 && ::stat(wide.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
    // a dangling link at the name is refused, and nothing appears where it points
    const std::string target = p::join(dir, "target"), link = p::join(dir, "link");
    JAGE_CHECK(::symlink(target.c_str(), link.c_str()) == 0 && !p::create_private(link, data) && !p::exists(target));
#endif
    JAGE_CHECK(p::remove_directory(dir));
}

// A stamp set is what a stat and a listing report, before and after the epoch and past 2033, to the 100 ns every back end keeps; a mount refuses it.
JAGE_TEST(file, set_modified_time_sets_the_stamp_a_stat_and_a_listing_report) {
    const jage::test::TempDir dir_tmp("platform-stamp", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string file = p::join(dir, "stamped.txt");
    JAGE_CHECK(p::write_text(file, "stamp"));
    const std::int64_t stamps[] = {1'600'000'000'000'000'000LL, 1'600'000'000'123'456'700LL, -86'400'000'000'000LL, 2'100'000'000'000'000'000LL};
    for (const std::int64_t stamp : stamps) {
        JAGE_CHECK(p::set_modified_time(file, stamp));
        p::FileInfo st;
        JAGE_CHECK(p::stat(file, st) && st.modified_ns == stamp && st.size == 5);
        std::vector<p::FileInfo> listed;
        JAGE_CHECK(p::list_directory(dir, listed) && listed.size() == 1 && listed[0].name == "stamped.txt" && listed[0].modified_ns == stamp);
    }
    // the change time moves with every write, under a stamp set back too, in the call for one file and in a listing
    p::FileInfo before, after;
    std::vector<p::FileInfo> listed_before, listed;
    JAGE_CHECK(p::stat_with_change_time(file, before) && before.changed_ns > stamps[0]);
    JAGE_CHECK(p::list_directory(dir, listed_before) && listed_before.size() == 1 && listed_before[0].changed_ns > stamps[0]);
    p::sleep_ns(50'000'000);
    JAGE_CHECK(p::write_text(file, "STAMP") && p::set_modified_time(file, before.modified_ns) && p::stat_with_change_time(file, after));
    JAGE_CHECK(after.modified_ns == before.modified_ns && after.size == before.size && after.changed_ns > before.changed_ns);
    JAGE_CHECK(p::list_directory(dir, listed) && listed.size() == 1 && listed[0].changed_ns > listed_before[0].changed_ns);
    const jage::test::TempDir mount_base("platform-stamp-mount", false);
    const std::string root = p::normalize(mount_base.child("pack"));
    auto tree = std::make_shared<FixedTree>();
    tree->files = {{"a.txt", bytes_of("mounted")}};
    p::mount(root, tree);
    JAGE_CHECK(!p::set_modified_time(p::join(root, "a.txt"), stamps[0]));
    p::unmount(root);
}

JAGE_TEST(file, owner_only_holds_for_the_path_itself_of_this_user_alone) {
    const jage::test::TempDir tmp("platform-owner-only");
    const std::string secret = tmp.child("secret.txt"), folder = tmp.child("private"), plain = tmp.child("plain.txt");
    const std::string text = "s";
    JAGE_CHECK(p::create_private(secret, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
    JAGE_CHECK(p::create_private_directories(folder) && p::write_text(plain, text));
    JAGE_CHECK(p::is_owner_only(secret) && p::is_owner_only(folder) && !p::is_owner_only(tmp.child("missing")));
#if !defined(_WIN32)
    JAGE_CHECK(!p::is_owner_only(plain));  // write_file leaves 0644
    JAGE_CHECK(::chmod(folder.c_str(), 0710) == 0 && !p::is_owner_only(folder) && ::chmod(folder.c_str(), 0700) == 0);
    const std::string link = tmp.child("link");
    JAGE_CHECK(::symlink(secret.c_str(), link.c_str()) == 0 && !p::is_owner_only(link));
#endif
    // what set_owner_only makes of a plain file is_owner_only accepts, also in an elevated Windows process
    JAGE_CHECK(p::set_owner_only(plain) && p::is_owner_only(plain));
}

#if defined(_WIN32)
namespace {
// A well-known account's SID in a buffer of its own.
struct KnownSid {
    alignas(SID) BYTE bytes[SECURITY_MAX_SID_SIZE] = {};
    explicit KnownSid(WELL_KNOWN_SID_TYPE type) {
        DWORD size = sizeof(bytes);
        if (::CreateWellKnownSid(type, nullptr, bytes, &size) == 0) std::printf("    no SID of well-known type %d (Windows error %lu)\n", static_cast<int>(type), ::GetLastError());
    }
    [[nodiscard]] PSID sid() { return bytes; }
};

// The process user's SID, freed with LocalFree.
struct UserSid {
    PSID sid = nullptr;
    UserSid() {
        const std::wstring text = std::filesystem::path(p::process_user_sid()).wstring();
        if (::ConvertStringSidToSidW(text.c_str(), &sid) == 0) std::printf("    the process user's SID does not convert (Windows error %lu)\n", ::GetLastError());
    }
    ~UserSid() { ::LocalFree(sid); }
    UserSid(const UserSid&) = delete;
    UserSid& operator=(const UserSid&) = delete;
};

// Sets the file's access list through the Win32 calls icacls uses: `entries` merged into its list, or alone and protected; the error printed.
bool set_entries(const std::string& file, std::span<EXPLICIT_ACCESS_W> entries, bool alone) {
    std::wstring w = std::filesystem::path(file).wstring();
    PACL old = nullptr, updated = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD r = alone ? ERROR_SUCCESS : ::GetNamedSecurityInfoW(w.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr, &sd);
    if (r == ERROR_SUCCESS) r = ::SetEntriesInAclW(static_cast<ULONG>(entries.size()), entries.data(), old, &updated);
    const SECURITY_INFORMATION what = DACL_SECURITY_INFORMATION | (alone ? PROTECTED_DACL_SECURITY_INFORMATION : 0u);
    if (r == ERROR_SUCCESS) r = ::SetNamedSecurityInfoW(w.data(), SE_FILE_OBJECT, what, nullptr, nullptr, updated, nullptr);
    ::LocalFree(updated);
    ::LocalFree(sd);
    if (r != ERROR_SUCCESS) std::printf("    the access list of %s was not set (Windows error %lu)\n", file.c_str(), r);
    return r == ERROR_SUCCESS;
}

EXPLICIT_ACCESS_W allow(PSID sid, DWORD mask, ACCESS_MODE mode, TRUSTEE_TYPE type) {
    EXPLICIT_ACCESS_W e{};
    e.grfAccessPermissions = mask;
    e.grfAccessMode = mode;
    e.grfInheritance = NO_INHERITANCE;
    e.Trustee.pMultipleTrustee = nullptr;
    e.Trustee.MultipleTrusteeOperation = NO_MULTIPLE_TRUSTEE;
    e.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    e.Trustee.TrusteeType = type;
    e.Trustee.ptstrName = static_cast<LPWSTR>(sid);
    return e;
}

// One explicit allow entry more for a well-known group, as icacls /grant gives it.
bool grant(const std::string& file, WELL_KNOWN_SID_TYPE who, DWORD mask) {
    KnownSid group(who);
    EXPLICIT_ACCESS_W e[] = {allow(group.sid(), mask, GRANT_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP)};
    return set_entries(file, e, false);
}

// The file's owner set to `sid`; the Windows error, ERROR_SUCCESS when it was set.
DWORD set_owner(const std::string& file, PSID sid) {
    std::wstring w = std::filesystem::path(file).wstring();
    return ::SetNamedSecurityInfoW(w.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, sid, nullptr, nullptr, nullptr);
}

// Whether the process token is elevated and holds Administrators enabled, as the engine's owner rule asks.
bool acting_as_administrator() {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const bool elevated = ::GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) != 0 && elevation.TokenIsElevated != 0;
    ::CloseHandle(token);
    KnownSid administrators(WinBuiltinAdministratorsSid);
    BOOL member = FALSE;
    return elevated && ::CheckTokenMembership(nullptr, administrators.sid(), &member) != 0 && member != FALSE;
}

// icacls run with `args`; a failure prints the command, its exit code and its output.
bool icacls(std::span<const std::string_view> args) {
    std::string root;
    p::ProcessResult ran;
    return p::get_env("SystemRoot", root) && jage::test::run_process(p::join(root, "System32/icacls.exe"), args, ran);
}

// The list a file of the user's profile has: the user, SYSTEM and Administrators with full access, protected, nothing inherited.
bool profile_entries(const std::string& file) {
    UserSid user;
    KnownSid system(WinLocalSystemSid), administrators(WinBuiltinAdministratorsSid);
    EXPLICIT_ACCESS_W entries[] = {allow(user.sid, FILE_ALL_ACCESS, SET_ACCESS, TRUSTEE_IS_USER), allow(system.sid(), FILE_ALL_ACCESS, SET_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP),
                                   allow(administrators.sid(), FILE_ALL_ACCESS, SET_ACCESS, TRUSTEE_IS_WELL_KNOWN_GROUP)};
    return user.sid != nullptr && set_entries(file, entries, true);
}

// A SID as its string, "?" when it has none.
std::string sid_text(PSID sid) {
    LPWSTR s = nullptr;
    if (sid == nullptr || ::ConvertSidToStringSidW(sid, &s) == 0) return "?";
    std::string out;
    for (const wchar_t* c = s; *c != L'\0'; ++c) out.push_back(static_cast<char>(*c));
    ::LocalFree(s);
    return out;
}

// is_key_file, and when it refuses, the fault, the owner and every entry of the file's list printed.
bool key_file(const std::string& file) {
    const p::KeyFileCheck c = p::check_key_file(file);
    if (c.fault == p::KeyFileFault::None) return true;
    std::wstring w = std::filesystem::path(file).wstring();
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD r = ::GetNamedSecurityInfoW(w.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &sd);
    if (r != ERROR_SUCCESS) {
        std::printf("    %s is no key file (fault %d); its list cannot be read (Windows error %lu)\n", file.c_str(), static_cast<int>(c.fault), r);
        return false;
    }
    std::printf("    %s is no key file (fault %d): owner %s, user %s, %u entries\n", file.c_str(), static_cast<int>(c.fault), sid_text(owner).c_str(), p::process_user_sid().c_str(),
                dacl == nullptr ? 0u : static_cast<unsigned>(dacl->AceCount));
    for (DWORD k = 0; dacl != nullptr && k < dacl->AceCount; ++k) {
        void* ace = nullptr;
        if (::GetAce(dacl, k, &ace) == 0) break;
        const ACE_HEADER* head = static_cast<const ACE_HEADER*>(ace);
        const bool simple = head->AceType == ACCESS_ALLOWED_ACE_TYPE || head->AceType == ACCESS_DENIED_ACE_TYPE;
        const ACCESS_ALLOWED_ACE* entry = static_cast<const ACCESS_ALLOWED_ACE*>(ace);  // a denied entry has the same layout
        const std::string who = simple ? sid_text(reinterpret_cast<PSID>(const_cast<DWORD*>(&entry->SidStart))) : std::string("(another kind)");
        std::printf("    entry %lu: type %u, flags 0x%02x, mask 0x%08lx, %s\n", static_cast<unsigned long>(k), static_cast<unsigned>(head->AceType),
                    static_cast<unsigned>(head->AceFlags), simple ? static_cast<unsigned long>(entry->Mask) : 0ul, who.c_str());
    }
    ::LocalFree(sd);
    return false;
}
}  // namespace
#endif

namespace {
// Whether `n` bytes at `at` are zero: bytes of a live allocation past a container's size, where ASan's container check would stop the read.
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline) __declspec(no_sanitize_address)
#else
__attribute__((noinline, no_sanitize("address")))
#endif
bool zeroed(const void* at, std::size_t n) {
    const volatile unsigned char* b = static_cast<const volatile unsigned char*>(at);
    for (std::size_t i = 0; i < n; ++i)
        if (b[i] != 0) return false;
    return true;
}
}  // namespace

// A secret source: env: and an owner-only file: read with white space cut; a value, an unset, empty or unnamed source, a missing file, a link and a
// file others may reach are refused, and no refusal holds the secret, the variable's name or the path; the printed remedy makes the file readable.
JAGE_TEST(file, a_secret_comes_from_a_variable_or_an_owner_only_file_and_a_refusal_never_holds_it) {
    const jage::test::TempDir tmp("platform-secret");
    const std::string secret = "7e57ab1e7e57ab1e", own = tmp.child("own.key"), wide = tmp.child("wide.key"), empty = tmp.child("empty.key");
    const std::string line = secret + "\n";
    const auto bytes = [](const std::string& t) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(t.data()), t.size()); };
    JAGE_CHECK(p::create_private(own, bytes(line)) && p::create_private(empty, bytes("\n")) && p::write_text(wide, line));
    JAGE_CHECK(p::set_env("JAGE_TEST_SECRET_SOURCE", " " + secret + " \r\n") && p::set_env("JAGE_TEST_SECRET_BLANK", " "));
    std::string value, error;
    JAGE_CHECK(p::is_secret_source("env:X") && p::is_secret_source("file:x") && !p::is_secret_source(secret) && !p::is_secret_source("ENV:X"));
    JAGE_CHECK(p::read_secret("--k", "env:JAGE_TEST_SECRET_SOURCE", value, error) && value == secret);
    JAGE_CHECK(p::is_key_file(own) && p::read_secret("--k", "file:" + own, value, error) && value == secret);
    // neither the secret nor what came after env: or file:, where a shell may have put the secret, shows in a refusal
    const auto refused = [&](const std::string& source, std::string_view says) {
        const std::size_t colon = source.find(':');
        const std::string named = colon == std::string::npos ? std::string() : source.substr(colon + 1);
        const bool ok = !p::read_secret("--k", source, value, error) && value.empty() && error.starts_with("--k") && error.find(says) != std::string::npos &&
                        error.find(secret.substr(0, 8)) == std::string::npos && (named.empty() || error.find(named) == std::string::npos);
        if (!ok) std::printf("    a refusal of %zu bytes of source did not read as expected\n", source.size());
        return ok;
    };
    JAGE_CHECK(refused(secret, "--k takes env:<VARIABLE> or file:<path>, never the secret itself"));
    JAGE_CHECK(refused("env:JAGE_TEST_SECRET_UNSET", "--k: the variable named after env: is not set"));
    JAGE_CHECK(refused("env:JAGE_TEST_SECRET_BLANK", "--k: the variable named after env: is empty"));
    JAGE_CHECK(refused("env:" + secret, "--k: the variable named after env: is not set"));
    JAGE_CHECK(refused("env:", "names no variable") && refused("file:", "names no path"));
    JAGE_CHECK(refused("file:" + tmp.child("missing.key"), "--k: no file at the path after file:"));
    JAGE_CHECK(refused("file:" + secret, "--k: no file at the path after file:"));
    JAGE_CHECK(refused("file:" + empty, "--k: the file at the path after file: is empty"));
    // the remedy's lines with <path> as that file, run as printed and in their order, make it a key file again
    const auto remedied = [&](const std::string& file) {
        if (p::read_secret("--k", "file:" + file, value, error)) return false;
        std::size_t lines = 0;
        for (std::size_t at = error.find("\n  "); at != std::string::npos; at = error.find("\n  ", at + 1)) {
            std::string command = error.substr(at + 3, error.find('\n', at + 3) == std::string::npos ? std::string::npos : error.find('\n', at + 3) - at - 3);
            for (std::size_t k = command.find("<path>"); k != std::string::npos; k = command.find("<path>", k + file.size())) command.replace(k, 6, file);
#if defined(_WIN32)
            std::vector<std::string> words;
            for (std::size_t k = command.find(' ') + 1; k < command.size();) {
                const bool quoted = command[k] == '"';
                const std::size_t end = quoted ? command.find('"', k + 1) : command.find(' ', k);
                words.push_back(command.substr(quoted ? k + 1 : k, (end == std::string::npos ? command.size() : end) - (quoted ? k + 1 : k)));
                k = end == std::string::npos ? command.size() : end + (quoted ? 2 : 1);
            }
            const std::vector<std::string_view> list(words.begin(), words.end());
            if (!command.starts_with("icacls ") || !icacls(list)) return false;
#else
            const std::string_view shell[] = {"-c", command};
            p::ProcessResult ran;
            if (!p::run_process(p::ProgramClass::Toolchain, "/bin/sh", shell, ran) || ran.exit_code != 0) return false;
#endif
            ++lines;
        }
        return lines >= 1 && p::is_key_file(file) && p::read_secret("--k", "file:" + file, value, error) && value == secret;
    };
#if defined(_WIN32)
    // the list of a profile file, which SYSTEM and Administrators may reach, is a key file's; the temp folder of a CI lane may give more
    JAGE_CHECK(profile_entries(wide) && key_file(wide) && p::read_secret("--k", "file:" + wide, value, error) && value == secret);
    // the entries icacls writes for Users:R, Users:W, Users:(X), Users:D and Everyone:(WD,AD)
    struct Entry {
        const char* name;
        WELL_KNOWN_SID_TYPE who;
        DWORD mask;
    };
    const Entry entries[] = {{"Users R", WinBuiltinUsersSid, FILE_GENERIC_READ},
                             {"Users W", WinBuiltinUsersSid, FILE_GENERIC_WRITE},
                             {"Users X", WinBuiltinUsersSid, FILE_EXECUTE},
                             {"Users D", WinBuiltinUsersSid, DELETE},
                             {"Everyone WD,AD", WinWorldSid, FILE_WRITE_DATA | FILE_APPEND_DATA}};
    std::size_t n = 0;
    for (const Entry& entry : entries) {
        const std::string file = tmp.child("acl-" + std::to_string(n++) + ".key");
        JAGE_CHECK(p::write_text(file, line) && profile_entries(file) && key_file(file) && grant(file, entry.who, entry.mask));
        const bool caught = !p::is_key_file(file) && !p::is_owner_only(file) && refused("file:" + file, "--k: the file at the path after file: can be read or changed by other accounts");
        if (!caught) std::printf("    the entry %s passed as a key file's\n", entry.name);
        JAGE_CHECK(caught);
    }
    // explicit entries for Users and Everyone stay after /inheritance:r and /grant:r alone: the remedy resets the list first
    JAGE_CHECK(grant(wide, WinBuiltinUsersSid, FILE_GENERIC_READ) && grant(wide, WinWorldSid, FILE_GENERIC_WRITE));
    JAGE_CHECK(!p::is_key_file(wide) && refused("file:" + wide, "can be read or changed by other accounts"));
    JAGE_CHECK(remedied(wide));
#else
    for (const unsigned mode : {0644u, 0640u, 0604u, 0620u}) {
        JAGE_CHECK(::chmod(wide.c_str(), static_cast<mode_t>(mode)) == 0 && !p::is_key_file(wide));
        JAGE_CHECK(refused("file:" + wide, "--k: the file at the path after file: can be read or changed by other users"));
    }
    JAGE_CHECK(::chmod(wide.c_str(), 0644) == 0 && remedied(wide));
    const std::string link = tmp.child("link.key");
    JAGE_CHECK(::symlink(own.c_str(), link.c_str()) == 0 && refused("file:" + link, "--k: the path after file: names a link"));
#endif
    const std::string big = tmp.child("big.key"), over(static_cast<std::size_t>(p::kMaxSecretBytes) + 1, 'a');
    JAGE_CHECK(p::create_private(big, bytes(over)) && refused("file:" + big, "at most 4096 bytes"));
    JAGE_CHECK(p::unset_env("JAGE_TEST_SECRET_SOURCE") && p::unset_env("JAGE_TEST_SECRET_BLANK"));
}

// A key file has one name and is the process user's: a second name (a hard link) is refused, and a file of another owner names both owners
// and the commands that hand it over; a secret's buffers are zeroed by a store the compiler keeps.
JAGE_TEST(file, a_key_file_has_one_name_and_another_owner_is_named_with_the_remedy) {
    const jage::test::TempDir tmp("platform-key-names");
    const std::string secret = "7e57ab1e7e57ab1e", own = tmp.child("own.key"), second = tmp.child("second.key");
    const std::string line = secret + "\n";
    JAGE_CHECK(p::create_private(own, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(line.data()), line.size())) && p::is_key_file(own));
    std::string value, error;
#if defined(_WIN32)
    JAGE_CHECK(::CreateHardLinkW(std::filesystem::path(second).wstring().c_str(), std::filesystem::path(own).wstring().c_str(), nullptr) != 0);
#else
    JAGE_CHECK(::link(own.c_str(), second.c_str()) == 0);
#endif
    std::vector<std::uint8_t> bytes;
    for (const std::string& name : {own, second}) {
        JAGE_CHECK(p::check_key_file(name).fault == p::KeyFileFault::Names && !p::is_key_file(name) && !p::read_key_file(name, 4096, bytes) && bytes.empty());
        JAGE_CHECK(!p::read_secret("--k", "file:" + name, value, error) && value.empty() && error.find("--k: the file at the path after file: has more than one name (a hard link)") == 0 &&
                   error.find(name) == std::string::npos && error.find(secret) == std::string::npos);
    }
    JAGE_CHECK(p::remove_file(second) && p::is_key_file(own) && p::read_secret("--k", "file:" + own, value, error) && value == secret);
    // another account's file, as a container's secret mount of root is for its user 1000
#if defined(_WIN32)
    std::string root;
    JAGE_CHECK(p::get_env("SystemRoot", root));
    const std::string foreign = p::join(root, "System32/ntoskrnl.exe");
    const p::KeyFileCheck c = p::check_key_file(foreign);
    JAGE_CHECK(c.fault == p::KeyFileFault::Owner && c.owner.find("S-1-5-80-") != std::string::npos && !c.user.empty());
    JAGE_CHECK(!p::read_secret("--k", "file:" + foreign, value, error) && error.find("--k: the file at the path after file: belongs to " + c.owner + " and jage runs as " + c.user) == 0 &&
               error.find("icacls \"<path>\" /setowner") != std::string::npos && error.find(foreign) == std::string::npos);
#else
    if (::geteuid() != 0) {
        const std::string user = std::to_string(::geteuid());
        const p::KeyFileCheck c = p::check_key_file("/etc/hosts");
        JAGE_CHECK(c.fault == p::KeyFileFault::Owner && c.owner == "0" && c.user == user);
        JAGE_CHECK(!p::read_secret("--k", "file:/etc/hosts", value, error) && error.find("--k: the file at the path after file: belongs to user 0 and jage runs as user " + user) == 0 &&
                   error.find("as root, with <path> that file, run:\n  chown " + user + " \"<path>\"\n  chmod 600 \"<path>\"") != std::string::npos && error.find("/etc/hosts") == std::string::npos);
    }
#endif
    // zeroing: a buffer, a string and a vector; the emptied containers keep their allocation, read past their size by zeroed
    std::array<std::uint8_t, 32> raw{};
    raw.fill(0xA5);
    {
        const p::WipeOnExit guard(raw.data(), raw.size());
    }
    JAGE_CHECK(std::all_of(raw.begin(), raw.end(), [](std::uint8_t b) { return b == 0; }));
    std::string text(200, 'k');
    const char* text_bytes = text.data();
    p::wipe(text);
    JAGE_CHECK(text.empty() && text.data() == text_bytes && text.capacity() >= 200 && zeroed(text_bytes, 200));
    std::vector<std::uint8_t> held(200, 0x5A);
    const std::uint8_t* held_bytes = held.data();
    {
        const p::WipeOnExit guard(held);
    }
    JAGE_CHECK(held.empty() && held.data() == held_bytes && held.capacity() >= 200 && zeroed(held_bytes, 200));
}

// The owner of an owner-only file: the user, or Administrators while the thread acts as an administrator (an elevated process's new files are
// that group's); a standard session of the same user refuses that file until the remedy's /setowner makes it the user's.
JAGE_TEST(file, a_file_administrators_own_passes_only_while_the_thread_acts_as_an_administrator) {
#if defined(_WIN32)
    const jage::test::TempDir tmp("platform-admin-owner");
    const std::string file = tmp.child("made.key"), own = tmp.child("own.key"), line = "7e57ab1e\n";
    UserSid user;
    KnownSid administrators(WinBuiltinAdministratorsSid);
    EXPLICIT_ACCESS_W alone[] = {allow(user.sid, FILE_ALL_ACCESS, SET_ACCESS, TRUSTEE_IS_USER)};
    JAGE_CHECK(user.sid != nullptr && p::write_text(file, line) && set_entries(file, alone, true));
    JAGE_CHECK(p::create_private(own, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(line.data()), line.size())));
    // what each check says in a standard session, which the restricted token is
    const auto standard = [](const std::string& path, bool& only_out, p::KeyFileFault& fault_out) {
        return jage::test::as_standard_session([&] {
            only_out = p::is_owner_only(path);
            fault_out = p::check_key_file(path).fault;
        });
    };
    bool owner_only = false;
    p::KeyFileFault fault = p::KeyFileFault::Missing;
    JAGE_CHECK(standard(own, owner_only, fault) && owner_only && fault == p::KeyFileFault::None);
    // only a token that acts as an administrator may make Administrators the owner; a standard session checks the user's files alone
    if (acting_as_administrator()) {
        const DWORD given = set_owner(file, administrators.sid());
        if (given != ERROR_SUCCESS) std::printf("    elevated: Administrators cannot own the file (Windows error %lu)\n", given);
        JAGE_CHECK(given == ERROR_SUCCESS);
        JAGE_CHECK(p::is_owner_only(file) && p::is_key_file(file));
        JAGE_CHECK(standard(file, owner_only, fault) && !owner_only && fault == p::KeyFileFault::Owner);
        const std::string sid = "*" + p::process_user_sid();
        const std::string_view to_user[] = {file, "/setowner", sid};
        JAGE_CHECK(icacls(to_user));
    } else {
        std::printf("    standard: this token does not act as an administrator, so no file is made Administrators' own\n");
    }
    JAGE_CHECK(p::is_owner_only(file) && p::is_key_file(file));
    JAGE_CHECK(standard(file, owner_only, fault) && owner_only && fault == p::KeyFileFault::None);
#else
    JAGE_CHECK(!jage::test::as_standard_session([] {}));
#endif
}

// Key files as Windows PowerShell 5.1 writes them: Out-File gives UTF-16 little-endian with its mark, Out-File -Encoding utf8 UTF-8 with its mark,
// both with CRLF; each reads as the key, and UTF-16 that holds more than ASCII is refused.
JAGE_TEST(file, a_key_file_in_utf16_or_with_a_byte_order_mark_reads_as_its_ascii) {
    const jage::test::TempDir tmp("platform-secret-text");
    const std::string secret = "7e57ab1e7e57ab1e";
    const auto utf16 = [&](bool little, std::string_view text) {
        std::vector<std::uint8_t> out{little ? std::uint8_t{0xFF} : std::uint8_t{0xFE}, little ? std::uint8_t{0xFE} : std::uint8_t{0xFF}};
        for (const char c : text) {
            out.push_back(little ? static_cast<std::uint8_t>(c) : std::uint8_t{0});
            out.push_back(little ? std::uint8_t{0} : static_cast<std::uint8_t>(c));
        }
        return out;
    };
    std::vector<std::uint8_t> utf8{0xEF, 0xBB, 0xBF};
    for (const char c : secret + "\r\n") utf8.push_back(static_cast<std::uint8_t>(c));
    std::vector<std::uint8_t> beyond = utf16(true, secret);
    beyond.insert(beyond.end(), {0xE9, 0x00});
    std::string value, error;
    std::size_t n = 0;
    for (const std::vector<std::uint8_t>& written : {utf16(true, secret + "\r\n"), utf16(false, secret + "\r\n"), utf8}) {
        const std::string file = tmp.child("text-" + std::to_string(n++) + ".key");
        JAGE_CHECK(p::create_private(file, written) && p::read_secret("--k", "file:" + file, value, error) && value == secret);
    }
    const std::string wrong = tmp.child("beyond.key");
    JAGE_CHECK(p::create_private(wrong, beyond) && !p::read_secret("--k", "file:" + wrong, value, error) && value.empty() &&
               error == "--k: the file at the path after file: is UTF-16 holding more than ASCII: write it as ASCII");
    JAGE_CHECK(p::shown_argument("--signing-key=" + secret) == "--signing-key=<value>" && p::shown_argument("--pack-key=main=" + secret) == "--pack-key=<value>" &&
               p::shown_argument("--json") == "--json");
}

// A file the user owns with Modify, readable by Users: set_owner_only narrows it without the right to set an owner, which Modify lacks.
JAGE_TEST(file, set_owner_only_narrows_a_file_the_user_owns_with_modify_alone) {
#if defined(_WIN32)
    const jage::test::TempDir tmp("platform-owner-modify");
    const std::string file = tmp.child("modify.txt"), sid = "*" + p::process_user_sid(), modify = sid + ":M";
    JAGE_CHECK(sid.starts_with("*S-1-5-") && p::write_text(file, "s"));
    const std::string_view own[] = {file, "/setowner", sid};
    const std::string_view narrow[] = {file, "/inheritance:r", "/grant:r", modify, "*S-1-5-32-545:R"};
    JAGE_CHECK(icacls(own));
    JAGE_CHECK(icacls(narrow));
    JAGE_CHECK(!p::is_owner_only(file));
    JAGE_CHECK(p::set_owner_only(file) && p::is_owner_only(file));
#else
    JAGE_CHECK(p::process_user_sid().empty());
#endif
}

// A file set_read_only made read-only is its owner's to write again after set_owner_only, as mode 0600 is on POSIX.
JAGE_TEST(file, set_owner_only_makes_a_read_only_file_writable_by_its_owner) {
    const jage::test::TempDir tmp("platform-owner-read-only");
    const std::string file = tmp.child("stored.cs");
    JAGE_CHECK(p::write_text(file, "before") && p::set_read_only(file));
    JAGE_CHECK(p::set_owner_only(file) && p::is_owner_only(file));
    std::string text;
    JAGE_CHECK(p::write_text(file, "after") && p::read_text(file, text) && text == "after");
}

#if defined(__APPLE__)
namespace {
// Gives `path` an entry that lets everyone read and write, handed on to the files and folders made below it.
bool give_everyone_an_inherited_entry(const std::string& path) {
    acl_t acl = ::acl_init(1);
    if (acl == nullptr) return false;
    acl_entry_t entry{};
    acl_permset_t perms{};
    acl_flagset_t flags{};
    uuid_t everyone{};
    const bool ok = ::mbr_gid_to_uuid(12, everyone) == 0 && ::acl_create_entry(&acl, &entry) == 0 && ::acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0 &&
                    ::acl_set_qualifier(entry, everyone) == 0 && ::acl_get_permset(entry, &perms) == 0 && ::acl_add_perm(perms, ACL_READ_DATA) == 0 &&
                    ::acl_add_perm(perms, ACL_WRITE_DATA) == 0 && ::acl_set_permset(entry, perms) == 0 && ::acl_get_flagset_np(entry, &flags) == 0 &&
                    ::acl_add_flag_np(flags, ACL_ENTRY_FILE_INHERIT) == 0 && ::acl_add_flag_np(flags, ACL_ENTRY_DIRECTORY_INHERIT) == 0 &&
                    ::acl_set_flagset_np(entry, flags) == 0 && ::acl_set_file(path.c_str(), ACL_TYPE_EXTENDED, acl) == 0;
    ::acl_free(acl);
    return ok;
}

bool has_access_list(const std::string& path) {
    acl_t acl = ::acl_get_file(path.c_str(), ACL_TYPE_EXTENDED);
    if (acl == nullptr) return false;
    ::acl_free(acl);
    return true;
}
}  // namespace
#endif

// macOS reads an access list before the mode bits: a 0600 file or 0700 folder with an entry is not owner-only, and none is made where one is handed on.
JAGE_TEST(file, an_inherited_access_entry_is_never_owner_only) {
#if defined(__APPLE__)
    const jage::test::TempDir tmp("platform-acl");
    const std::string shared = tmp.child("shared");
    JAGE_CHECK(p::create_directories(shared) && give_everyone_an_inherited_entry(shared));
    const std::string text = "token";
    const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    const std::string secret = p::join(shared, "secret.json"), folder = p::join(shared, "debug");
    JAGE_CHECK(!p::create_private(secret, data) && !p::exists(secret));
    JAGE_CHECK(!p::create_private_directories(folder));
    const std::string plain = p::join(shared, "plain.json"), made = p::join(shared, "made");
    JAGE_CHECK(p::write_text(plain, text) && ::chmod(plain.c_str(), 0600) == 0 && ::mkdir(made.c_str(), 0700) == 0);
    JAGE_CHECK(has_access_list(plain) && has_access_list(made));
    JAGE_CHECK(!p::is_owner_only(plain) && !p::is_owner_only(made));
    std::vector<std::uint8_t> out;
    JAGE_CHECK(!p::read_owner_only_bounded(plain, 64, out));
#endif
}

// The check and the read go through one descriptor: an owner-only file is read, a link to it, a file others can read and a folder are not.
JAGE_TEST(file, an_owner_only_read_checks_the_file_it_reads) {
    const jage::test::TempDir tmp("platform-owner-only-read");
    const std::string secret = tmp.child("secret.txt"), plain = tmp.child("plain.txt"), folder = tmp.child("private");
    const std::string text = "secret";
    JAGE_CHECK(p::create_private(secret, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
    JAGE_CHECK(p::write_text(plain, text) && p::create_private_directories(folder));
    std::vector<std::uint8_t> out;
    JAGE_CHECK(p::read_owner_only_bounded(secret, 64, out) && std::string(out.begin(), out.end()) == text);
    JAGE_CHECK(!p::read_owner_only_bounded(secret, 5, out));
    JAGE_CHECK(!p::read_owner_only_bounded(plain, 64, out) && !p::read_owner_only_bounded(folder, 64, out) && !p::read_owner_only_bounded(tmp.child("missing"), 64, out));
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(plain.c_str(), 0600) == 0 && p::read_owner_only_bounded(plain, 64, out) && ::chmod(plain.c_str(), 0644) == 0);
    JAGE_CHECK(!p::read_owner_only_bounded(plain, 64, out));
    const std::string link = tmp.child("link");
    JAGE_CHECK(::symlink(secret.c_str(), link.c_str()) == 0 && !p::read_owner_only_bounded(link, 64, out));
#endif
}

#if !defined(_WIN32)
namespace {
// The process's file mode mask while it lives; the mask before it comes back.
class ModeMask {
public:
    explicit ModeMask(::mode_t mask) : before_(::umask(mask)) {}
    ~ModeMask() { (void)::umask(before_); }
    ModeMask(const ModeMask&) = delete;
    ModeMask& operator=(const ModeMask&) = delete;

private:
    ::mode_t before_;
};

std::string modes_of(const std::string& root, std::initializer_list<std::string_view> folders) {
    std::string out;
    for (const std::string_view f : folders) {
        char mode[8];
        std::snprintf(mode, sizeof mode, " %03o", p::file_mode(p::join(root, f)) & 0777u);
        out += mode;
    }
    return out;
}
}  // namespace
#endif

// Bug: a runtime that narrows the process's mask to 0177 for a moment left a folder made just then closed to its own owner, for good.
JAGE_TEST(file, a_folder_made_under_a_narrowed_mask_is_open_to_its_owner_and_to_nobody_else) {
#if defined(_WIN32)
    std::printf("skipped: Windows has no file mode mask\n");
#else
    for (const ::mode_t mask : {::mode_t{0177}, ::mode_t{0777}}) {
        const jage::test::TempDir tmp("platform-narrow-mask");
        const std::string text = "x";
        const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
        p::HeldFolder held;
        std::string error;
        bool nested = false, own = false, alone = false, taken = false, below = false, through = false;
        JAGE_CHECK(held.open(tmp.path(), error));
        {
            const ModeMask narrow(mask);
            nested = p::create_directories(tmp.child("new/nested/deep"));
            own = p::create_private_directories(tmp.child("private"));
            alone = p::detail::create_private_directory(tmp.child("alone"), taken);
            below = p::write_file_below(tmp.path(), "below/file", data, error, true);
            through = held.write_below("held/file", data, error);
        }
        const std::string modes = modes_of(tmp.path(), {"new", "new/nested", "new/nested/deep", "private", "alone", "below", "held"});
        std::printf("    made under the mask %03o:%s\n", static_cast<unsigned>(mask), modes.c_str());
        JAGE_CHECK(nested && own && alone && below && through);
        JAGE_CHECK(modes == " 700 700 700 700 700 700 700");
    }
#endif
}

JAGE_TEST(file, a_users_own_mask_keeps_its_effect_on_a_new_folder_and_an_old_one_stays_as_it_is) {
#if defined(_WIN32)
    std::printf("skipped: Windows has no file mode mask\n");
#else
    for (const auto& [mask, wanted] : {std::pair<::mode_t, std::string_view>{0022, " 755 755"}, {0027, " 750 750"}, {0077, " 700 700"}}) {
        const jage::test::TempDir tmp("platform-own-mask");
        {
            const ModeMask own(mask);
            JAGE_CHECK(p::create_directories(tmp.child("new/deep")));
        }
        JAGE_CHECK(modes_of(tmp.path(), {"new", "new/deep"}) == wanted);
        JAGE_CHECK(p::set_file_mode(tmp.child("new/deep"), 0600) && p::create_directories(tmp.child("new/deep")));
        JAGE_CHECK(modes_of(tmp.path(), {"new/deep"}) == " 600");
    }
#endif
}

JAGE_TEST(file, a_folder_born_closed_to_its_owner_is_opened_again_and_one_locked_on_purpose_stays) {
#if defined(_WIN32)
    std::printf("skipped: Windows has no file mode mask\n");
#else
    const jage::test::TempDir tmp("platform-reopen");
    const std::string folder = tmp.child("folder"), link = tmp.child("link"), file = tmp.child("file");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(file, "x") && ::symlink(folder.c_str(), link.c_str()) == 0);
    for (const auto& [before, after] : {std::pair<std::uint32_t, std::string_view>{0600, " 700"}, {0640, " 740"}, {0644, " 744"}}) {
        JAGE_CHECK(p::set_file_mode(folder, before) && !p::reopen_own_folder(link) && !p::reopen_own_folder(link + "/") && p::file_mode(folder) == before);
        JAGE_CHECK(p::reopen_own_folder(folder) && modes_of(tmp.path(), {"folder"}) == after && !p::reopen_own_folder(folder));
    }
    for (const std::uint32_t locked : {0555u, 0500u, 0400u, 0300u, 0055u, 0u, 0700u})
        JAGE_CHECK(p::set_file_mode(folder, locked) && !p::reopen_own_folder(folder) && p::file_mode(folder) == locked);
    JAGE_CHECK(p::set_file_mode(file, 0600) && !p::reopen_own_folder(file) && p::file_mode(file) == 0600u && !p::reopen_own_folder(tmp.child("missing")));
    if (::geteuid() != 0) {
        std::printf("skipped: a folder of another user requires root (euid %u)\n", static_cast<unsigned>(::geteuid()));
        return;
    }
    JAGE_CHECK(p::set_file_mode(folder, 0600) && ::chown(folder.c_str(), 65534, static_cast<gid_t>(-1)) == 0);
    JAGE_CHECK(!p::reopen_own_folder(folder) && p::file_mode(folder) == 0600u);
#endif
}

JAGE_TEST(file, a_private_folder_is_never_made_through_a_link) {
#if !defined(_WIN32)
    const jage::test::TempDir tmp("platform-private-link");
    const std::string victim = tmp.child("victim"), link = tmp.child("link");
    JAGE_CHECK(p::create_directories(victim) && ::chmod(victim.c_str(), 0755) == 0);
    JAGE_CHECK(::symlink(victim.c_str(), link.c_str()) == 0);
    JAGE_CHECK(!p::create_private_directories(link));
    struct stat st{};
    JAGE_CHECK(::stat(victim.c_str(), &st) == 0 && (st.st_mode & 0777) == 0755);
#else
    // a junction needs no privilege; a followed one would narrow the victim to the owner's list
    const jage::test::TempDir tmp("platform-private-link");
    std::string victim = tmp.child("victim"), link = tmp.child("link");
    std::replace(victim.begin(), victim.end(), '/', '\\');
    std::replace(link.begin(), link.end(), '/', '\\');
    JAGE_CHECK(p::create_directories(victim));
    std::string shell;
    if (!p::get_env("ComSpec", shell) || shell.empty()) shell = "C:\\Windows\\System32\\cmd.exe";
    p::ProcessResult r;
    const std::string_view args[] = {"/c", "mklink", "/J", link, victim};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0 && p::is_link(link));
    JAGE_CHECK(!p::create_private_directories(link) && !p::is_owner_only(link) && !p::is_owner_only(victim));
#endif
}

#if defined(_WIN32)
// LocalSystem as owner needs the restore privilege, which an elevated token holds disabled; a folder it owns keeps owner and list.
JAGE_TEST(file, a_private_folder_owned_by_another_account_is_refused_and_left_as_it_is) {
    const jage::test::TempDir tmp("platform-private-other");
    const std::string folder = tmp.child("other");
    JAGE_CHECK(p::create_directories(folder));
    std::wstring w(folder.begin(), folder.end());
    std::array<std::uint8_t, SECURITY_MAX_SID_SIZE> local_system{};
    DWORD sid_size = static_cast<DWORD>(local_system.size());
    JAGE_CHECK(::CreateWellKnownSid(WinLocalSystemSid, nullptr, local_system.data(), &sid_size) != 0);
    unsigned long error = ERROR_SUCCESS;
    {
        const p::tests::HeldPrivilege restore(L"SeRestorePrivilege");
        error = restore.error;
        if (error == ERROR_SUCCESS) error = ::SetNamedSecurityInfoW(w.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, local_system.data(), nullptr, nullptr, nullptr);
    }
    if (error == ERROR_PRIVILEGE_NOT_HELD || error == ERROR_NOT_ALL_ASSIGNED) {
        std::printf("skipped: making LocalSystem the folder's owner needs the restore privilege, which this token lacks (Windows error %lu)\n", error);
        return;
    }
    if (error != ERROR_SUCCESS) std::printf("    making LocalSystem the folder's owner failed with Windows error %lu\n", error);
    JAGE_CHECK(error == ERROR_SUCCESS);
    if (error != ERROR_SUCCESS) return;
    struct Seen {
        std::mutex mu;
        std::vector<std::string> errors;
    } seen;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity != jage::core::Severity::Error || d.subsystem != "platform") return;
        auto* s = static_cast<Seen*>(user);
        std::lock_guard lk(s->mu);
        s->errors.emplace_back(d.message);
    }, &seen, nullptr);
    // the question answers without the Error that the refusal writes
    const bool another = p::owned_by_another(folder), quiet = seen.errors.empty();
    const bool made = p::create_private_directories(folder);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(another && quiet && !p::owned_by_another(tmp.path()) && !p::owned_by_another(tmp.child("none")));
    JAGE_CHECK(!made && !p::is_owner_only(folder));
    JAGE_CHECK(seen.errors.size() == 1 && seen.errors[0].find("is owned by") != std::string::npos && seen.errors[0].find("S-1-5-18") != std::string::npos);
    PSID now = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    JAGE_CHECK(::GetNamedSecurityInfoW(w.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &now, nullptr, nullptr, nullptr, &sd) == ERROR_SUCCESS && now != nullptr &&
               ::EqualSid(now, local_system.data()) != 0);
    if (sd != nullptr) ::LocalFree(sd);
}
#else
// On POSIX, an existing 0700 or wider folder owned by another uid is refused and left unchanged; runs as root, skips otherwise.
JAGE_TEST(file, a_private_folder_owned_by_another_account_is_refused_and_left_as_it_is) {
    if (::geteuid() != 0) {
        std::printf("skipped: changing folder ownership to another uid requires root (euid %u)\n", static_cast<unsigned>(::geteuid()));
        return;
    }
    const jage::test::TempDir tmp("platform-private-other");
    const uid_t other_uid = 65534;
    for (const mode_t mode : {mode_t{0700}, mode_t{0755}}) {
        const std::string folder = tmp.child(mode == 0700 ? "other-0700" : "other-0755");
        JAGE_CHECK(::mkdir(folder.c_str(), mode) == 0);
        JAGE_CHECK(::chmod(folder.c_str(), mode) == 0);
        JAGE_CHECK(::chown(folder.c_str(), other_uid, static_cast<gid_t>(-1)) == 0);
        JAGE_CHECK(!p::create_private_directories(folder));
        JAGE_CHECK(!p::is_owner_only(folder));
        struct ::stat st{};
        JAGE_CHECK(::lstat(folder.c_str(), &st) == 0 && st.st_uid == other_uid && static_cast<mode_t>(st.st_mode & 0777) == mode);
    }
}
#endif

JAGE_TEST(process, utf8_arguments_survive_a_child_start_in_a_unicode_folder) {
    const jage::test::TempDir temp("utf8-entry");
    const std::string dir = p::join(temp.path(), "Größe Ä");
    const std::string name = "Bäume Wald 木.txt";
    const std::string text = "Eiche 2 \"🌳\"";
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, name), text));
    const std::string_view args[] = {"utf8-entry", name, text, "", "a \\"};
    const std::pair<std::string, std::string> env[] = {{"TEST_UTF8_ENTRY_PATH", name}};
    p::ProcessResult result;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, result, dir, env) && result.exit_code == 0);
}

// cmd.exe took the /c of C:/Windows/System32/cmd.exe for its option and ran nothing of its line.
JAGE_TEST(process, a_windows_start_names_its_program_with_backslashes_and_keeps_its_arguments) {
    using p::detail::quoted_argument, p::detail::quoted_program;
    JAGE_CHECK(quoted_program("C:/Windows/System32/cmd.exe") == R"(C:\Windows\System32\cmd.exe)");
    JAGE_CHECK(quoted_program("C:/Program Files/a b/tool.exe") == R"("C:\Program Files\a b\tool.exe")");
    JAGE_CHECK(quoted_program("//server/share/tool.exe") == R"(\\server\share\tool.exe)");
    JAGE_CHECK(quoted_program("//server/a share/tool.exe") == R"("\\server\a share\tool.exe")");
    JAGE_CHECK(quoted_program(R"(\\?\C:\a b\tool.exe)") == R"("\\?\C:\a b\tool.exe")");
    JAGE_CHECK(quoted_program("git") == "git" && quoted_program("tools/Größe 木.exe") == R"("tools\Größe 木.exe")");
    // a path that comes with quotation marks names no program, with them escaped as before
    JAGE_CHECK(quoted_program(R"("C:/a b/tool.exe")") == R"("\"C:\a b\tool.exe\"")");
    JAGE_CHECK(quoted_argument("/c") == "/c" && quoted_argument("C:/a/b") == "C:/a/b" && quoted_argument("").size() == 2);
    JAGE_CHECK(quoted_argument("set > result.txt") == R"("set > result.txt")" && quoted_argument(R"(a \)") == R"("a \\")");
    JAGE_CHECK(quoted_argument(R"(say \"x")") == R"("say \\\"x\"")" && quoted_argument(R"(C:\a\)") == R"(C:\a\)");
}

JAGE_TEST(process, secure_random_fills_every_byte) {
    std::uint8_t a[300] = {}, b[300] = {};
    JAGE_CHECK(p::secure_random(a) && p::secure_random(b));
    JAGE_CHECK(std::memcmp(a, b, sizeof a) != 0);
    int zero_tail = 0;
    for (std::size_t i = 256; i < sizeof a; ++i) zero_tail += a[i] == 0 && b[i] == 0;
    JAGE_CHECK(zero_tail < 10);  // bytes past one getentropy call are filled too
}

JAGE_TEST(net, accept_names_the_peer_and_shutdown_ends_the_stream) {
    p::TcpListener listener;
    JAGE_CHECK(listener.listen("127.0.0.1", 0));
    p::TcpStream client, server;
    JAGE_CHECK(client.connect("127.0.0.1", listener.port(), 5000));
    p::SocketAddress peer{};
    JAGE_CHECK(listener.accept(server, 5000, &peer));
    JAGE_CHECK(p::format_address(peer).starts_with("127.0.0.1:") && peer.port != 0 && peer.port != listener.port());
    server.shutdown();
    JAGE_CHECK(server.open() && client.wait_readable(5000));
    std::uint8_t byte[1];
    JAGE_CHECK(client.recv_some(byte) == 0);
}

// A loopback port nobody listens on refuses the connect at once on every system, well inside its time-out.
JAGE_TEST(net, a_closed_loopback_port_is_refused_at_once) {
    // a port another process takes between close and connect is skipped for a fresh one
    bool refused = false;
    for (int attempt = 0; attempt < 3 && !refused; ++attempt) {
        std::uint16_t port = 0;
        {
            p::TcpListener gone;
            JAGE_CHECK(gone.listen("127.0.0.1", 0));
            port = gone.port();
        }
        p::TcpStream client;
        const std::int64_t start = p::monotonic_ns();
        refused = !client.connect("127.0.0.1", port, 5000);
        const double seconds = static_cast<double>(p::monotonic_ns() - start) / 1e9;
        if (refused) (void)jage::test::hang_guard("refusal of a closed loopback port", seconds, 1.0, "s");
    }
    JAGE_CHECK(refused);
}

// A listener's queue holds a burst of connects before its first accept: a full queue resets a loopback connect at once on macOS and Windows.
JAGE_TEST(net, a_listeners_queue_holds_a_burst_of_connects_before_its_first_accept) {
    constexpr int kClients = 100;
    p::TcpListener listener;
    JAGE_CHECK(listener.listen("127.0.0.1", 0));
    std::vector<p::TcpStream> clients(kClients), taken(kClients);
    int connected = 0, accepted = 0;
    for (p::TcpStream& c : clients) connected += c.connect("127.0.0.1", listener.port(), 5000) ? 1 : 0;
    for (p::TcpStream& s : taken) accepted += listener.accept(s, 5000) ? 1 : 0;
    JAGE_CHECK(connected == kClients);
    JAGE_CHECK(accepted == kClients);
}

// Windows' select may time out one timer tick (15.6 ms) early: the socket waits wait again for what is left
JAGE_TEST(net, a_wait_that_times_out_early_waits_again_until_its_deadline) {
    constexpr std::int64_t tick_ns = 15'600'000;
    constexpr std::int64_t until_ns = std::int64_t{1'000'000'000} + 1'997'000'000;
    std::int64_t clock_ns = 1'000'000'000;
    int calls = 0;
    const auto now = [&] { return clock_ns; };
    const auto early_once = [&](std::int64_t left_us) {
        ++calls;
        clock_ns += left_us * 1000 - (calls == 1 ? tick_ns : 0);
        return calls > 10 ? 1 : 0;
    };
    JAGE_CHECK(p::detail::wait_until(until_ns, now, early_once) == 0);
    JAGE_CHECK(clock_ns >= until_ns);
    JAGE_CHECK(calls == 2);
}

JAGE_TEST(net, a_wait_reports_readiness_and_failure_at_once) {
    const std::int64_t clock_ns = 0;
    int calls = 0;
    const auto now = [&] { return clock_ns; };
    JAGE_CHECK(p::detail::wait_until(50'000'000, now, [&](std::int64_t) { ++calls; return 1; }) == 1);
    JAGE_CHECK(p::detail::wait_until(50'000'000, now, [&](std::int64_t) { ++calls; return -1; }) == -1);
    JAGE_CHECK(calls == 2);
}

// a contract check of the real waits; the deterministic pin of the early wake is the fake-clock case
JAGE_TEST(net, a_silent_socket_waits_out_its_time_out) {
    p::TcpListener silent;
    JAGE_CHECK(silent.listen("127.0.0.1", 0));
    p::TcpStream client;
    JAGE_CHECK(client.connect("127.0.0.1", silent.port(), 5000));
    for (int i = 0; i < 5; ++i) {
        const std::int64_t start = p::monotonic_ns();
        JAGE_CHECK(!client.wait_readable(50));
        JAGE_CHECK(p::monotonic_ns() - start >= 50'000'000);
    }
}

JAGE_TEST(file, exclusive_creates_and_appends) {
    const jage::test::TempDir dir_tmp_6("platform-claims", false);
    const std::string& dir = dir_tmp_6.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string claim = p::join(dir, "claim");
    for (int round = 0; round < 20; ++round) {
        std::atomic<int> won{0}, existed{0};
        {
            std::vector<jage::test::Thread> threads;
            for (int t = 0; t < 8; ++t)
                threads.emplace_back([&, t] {
                    const std::string body = "owner " + std::to_string(t);
                    bool exists = false;
                    if (p::create_exclusive(claim, std::span(reinterpret_cast<const std::uint8_t*>(body.data()), body.size()), &exists)) won.fetch_add(1);
                    else if (exists) existed.fetch_add(1);
                });
        }
        JAGE_CHECK(won.load() == 1 && existed.load() == 7);
        std::string text;
        JAGE_CHECK(p::read_text(claim, text) && text.starts_with("owner "));
        JAGE_CHECK(p::remove_file(claim));
    }
    bool exists = true;
    JAGE_CHECK(!p::create_exclusive(p::join(dir, "no/such/dir/claim"), {}, &exists) && !exists);
    const std::string journal = p::join(dir, "journal.jsonl");
    {
        std::vector<jage::test::Thread> threads;
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&, t] {
                p::AppendFile f;
                JAGE_CHECK(f.open(journal));
                for (int i = 0; i < 500; ++i) JAGE_CHECK(f.write("{\"thread\":" + std::to_string(t) + ",\"line\":" + std::to_string(i) + ",\"pad\":\"" + std::string(static_cast<std::size_t>(i % 97), 'x') + "\"}\n"));
                JAGE_CHECK(f.sync());
            });
    }
    std::string text;
    JAGE_CHECK(p::read_text(journal, text));
    std::vector<int> seen(8 * 500, 0);
    std::size_t lines = 0, start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        JAGE_CHECK(end != std::string::npos);
        if (end == std::string::npos) break;
        const std::string line = text.substr(start, end - start);
        int t = -1, i = -1;
        JAGE_CHECK(std::sscanf(line.c_str(), "{\"thread\":%d,\"line\":%d,", &t, &i) == 2 && t >= 0 && t < 8 && i >= 0 && i < 500);
        if (t >= 0 && t < 8 && i >= 0 && i < 500) ++seen[static_cast<std::size_t>(t * 500 + i)];
        JAGE_CHECK(line.size() == std::to_string(t).size() + std::to_string(i).size() + 28 + static_cast<std::size_t>(i % 97));
        ++lines;
        start = end + 1;
    }
    JAGE_CHECK(lines == 4000);
    for (const int n : seen) JAGE_CHECK(n == 1);
    // a journal is read while its writer holds it open, and the writer goes on appending
    {
        p::AppendFile live;
        JAGE_CHECK(live.open(journal) && live.write("{\"live\":1}\n"));
        std::string now;
        JAGE_CHECK(p::read_text(journal, now) && now.ends_with("{\"live\":1}\n"));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(journal, bytes) && bytes.size() == now.size());
        p::MappedFile mapped;
        JAGE_CHECK(mapped.open(journal) && mapped.bytes().size() == now.size());
        JAGE_CHECK(live.write("{\"live\":2}\n") && p::read_text(journal, now) && now.ends_with("{\"live\":2}\n"));
    }
    JAGE_CHECK(p::remove_directory(dir));
}

// A new append file refuses any name that is there, a link included; an existing one opens only as a regular file at its own name.
JAGE_TEST(file, an_append_file_made_new_or_opened_existing_never_replaces_a_file_or_follows_a_link) {
    const jage::test::TempDir dir_tmp("platform-append-new", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string log = p::join(dir, "log"), other = p::join(dir, "other");
    JAGE_CHECK(p::write_text(other, "theirs\n"));
    p::AppendFile f;
    bool exists = true;
    JAGE_CHECK(f.create_new(log, &exists) && !exists && f.write("head\n"));
    f.close();
    JAGE_CHECK(!f.create_new(other, &exists) && exists && !f.create_new(log, &exists) && exists);
    std::string head;
    char last = 0;
    JAGE_CHECK(f.open_existing(log, head, 5) && head == "head\n" && f.last_byte(last) && last == '\n' && f.write("more") && f.last_byte(last) && last == 'e' && f.write("\n"));
    f.close();
    JAGE_CHECK(f.create_new(p::join(dir, "fresh"), &exists) && !f.last_byte(last));
    f.close();
    std::string back;
    JAGE_CHECK(p::read_text(log, back) && back == "head\nmore\n" && p::read_text(other, back) && back == "theirs\n");
    JAGE_CHECK(!f.open_existing(p::join(dir, "absent"), head, 5) && !f.open_existing(dir, head, 5) && !p::exists(p::join(dir, "absent")));
    // below a root through folder handles: the same, and a folder link out on the way refused
    const jage::test::TempDir away_tmp("platform-append-away");
    const std::string root = p::resolved_path(dir), away = away_tmp.path();
    std::string why;
    JAGE_CHECK(p::create_directory_link(away, p::join(dir, "out")));
    JAGE_CHECK(f.create_new_below(root, "below", why, &exists) && !exists && why.empty() && f.write("b\n"));
    f.close();
    JAGE_CHECK(!f.create_new_below(root, "below", why, &exists) && exists && why.empty() && f.open_existing_below(root, "below", head, 5, why) && head == "b\n");
    f.close();
    JAGE_CHECK(!f.create_new_below(root, "out/x", why, &exists) && !exists && why.find("outside") != std::string::npos && !p::exists(p::join(away, "x")));
    JAGE_CHECK(!f.open_existing_below(root, "out/x", head, 5, why) && why.find("outside") != std::string::npos);
#if defined(_WIN32)
    // a stream of an existing file is no new file
    JAGE_CHECK(!f.create_new(other + ":s", &exists) && !exists && !f.open_existing(other + ":s", head, 5) && p::read_text(other, back) && back == "theirs\n");
#endif
#if !defined(_WIN32)
    const std::string link = p::join(dir, "link"), dangling = p::join(dir, "dangling");
    JAGE_CHECK(::symlink(log.c_str(), link.c_str()) == 0 && ::symlink(p::join(dir, "nothing").c_str(), dangling.c_str()) == 0);
    JAGE_CHECK(!f.open_existing(link, head, 5) && !f.create_new(link, &exists) && exists);
    JAGE_CHECK(!f.create_new(dangling, &exists) && exists && !p::exists(p::join(dir, "nothing")));
    JAGE_CHECK(p::read_text(log, back) && back == "head\nmore\n");
#endif
    JAGE_CHECK(p::remove_directory(dir));
}

// A held lock refuses a second holder and says it is busy, the holder's note is readable by others, and the free file locks again.
JAGE_TEST(file, a_file_lock_reports_busy_and_carries_the_holders_note) {
    const jage::test::TempDir dir_tmp_7("platform-lock", false);
    const std::string& dir = dir_tmp_7.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string path = p::join(dir, "holder.lock");
    p::FileLock first, second;
    bool busy = true;
    std::string note = "stale";
    JAGE_CHECK(first.acquire(path, &busy) && !busy && first.held());
    JAGE_CHECK(p::FileLock::read_note(path, note) && note.empty());
    JAGE_CHECK(first.write_note("pid 1234\nsince 56\n") && p::FileLock::read_note(path, note) && note == "pid 1234\nsince 56\n");
    JAGE_CHECK(!second.acquire(path, &busy) && busy && !second.held());
    JAGE_CHECK(!second.acquire_shared(path, &busy) && busy && !second.held());
    JAGE_CHECK(first.write_note("pid 7\n") && p::FileLock::read_note(path, note) && note == "pid 7\n");
    busy = true;
    JAGE_CHECK(!second.acquire(p::join(dir, "no/such/dir/holder.lock"), &busy) && !busy);
    JAGE_CHECK(!second.write_note("not held"));
    first.release();
    JAGE_CHECK(!first.held() && p::exists(path));
    p::FileLock reader;
    JAGE_CHECK(reader.acquire_shared(path, &busy) && !busy);
    JAGE_CHECK(first.acquire_shared(path, &busy) && !busy);
    JAGE_CHECK(!first.write_note("reader") && p::FileLock::read_note(path, note) && note == "pid 7\n");
    first.release();
    JAGE_CHECK(!second.acquire(path, &busy) && busy);
    reader.release();
    JAGE_CHECK(second.acquire(path, &busy) && !busy && second.held());
    second.release();
    JAGE_CHECK(p::remove_directory(dir));
}

// Eight writers replace one file while a reader checks every read is one whole version; no temp file is left.
JAGE_TEST(file, concurrent_rewrites_are_whole_files) {
    const jage::test::TempDir dir_tmp_8("platform-replace", false);
    const std::string& dir = dir_tmp_8.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string target = p::join(dir, "cache.bin");
    JAGE_CHECK(p::temp_sibling(target) != p::temp_sibling(target));
    constexpr std::size_t kSize = 64 * 1024;
    JAGE_CHECK(p::write_file(target, std::vector<std::uint8_t>(kSize, 9)));
    std::atomic<int> writers_left{8}, write_failures{0}, torn{0};
    std::atomic<std::uint64_t> reads{0};
    std::vector<jage::test::Thread> threads;
    threads.emplace_back([&] {
        std::vector<std::uint8_t> got;
        while (writers_left.load() > 0) {
            if (!p::read_file(target, got)) continue;
            ++reads;
            bool whole = got.size() == kSize;
            for (std::size_t i = 1; whole && i < got.size(); ++i) whole = got[i] == got[0];
            if (!whole) ++torn;
        }
    });
    // the reader's first read before any write; each writer writes on until the reader has read twice after its own first write
    const jage::test::HangDeadline deadline;
    while (reads.load() == 0 && threads.front().started() && deadline.open()) std::this_thread::yield();
    if (reads.load() == 0) std::printf("    the deadline passed waiting for the reader's first read\n");
    JAGE_CHECK(reads.load() > 0);
    std::atomic<int> overlapped{0};
    for (int w = 0; w < 8; ++w)
        threads.emplace_back([&, w] {
            const std::vector<std::uint8_t> bytes(kSize, static_cast<std::uint8_t>(w + 1));
            std::uint64_t mine = 0;
            for (int i = 0; i < 40 || (reads.load() < mine + 2 && deadline.open()); ++i) {
                bool ok = false;
                if (i % 2 == 0) ok = p::write_file(target, bytes);
                else {
                    const std::string tmp = p::temp_sibling(target);
                    ok = p::write_file(tmp, bytes) && (i % 4 == 1 ? p::replace_file(tmp, target) : p::replace_flushed_file(tmp, target));  // a serialiser's own file, then the swap
                }
                if (!ok) ++write_failures;
                if (i == 0) mine = reads.load();
            }
            if (reads.load() >= mine + 2) ++overlapped;
            else std::printf("    the deadline passed waiting for two reads during writer %d's writes\n", w);
            --writers_left;
        });
    for (jage::test::Thread& t : threads) t.join();
    if (write_failures.load() != 0 || torn.load() != 0)
        std::printf("    %d writes failed, %d of %llu reads torn\n", write_failures.load(), torn.load(), static_cast<unsigned long long>(reads.load()));
    JAGE_CHECK(write_failures.load() == 0 && torn.load() == 0 && overlapped.load() == 8);
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(dir, entries) && entries.size() == 1 && entries[0].name == "cache.bin");
    JAGE_CHECK(!p::replace_file(p::join(dir, "missing.tmp"), target) && p::exists(target));
    JAGE_CHECK(p::remove_directory(dir));
}

JAGE_TEST(file, a_flushed_file_takes_its_place_without_a_second_flush) {
    const jage::test::TempDir root("platform-replace-flushed");
    const std::string target = root.child("scene.json");
    std::atomic<int> flushes{0};
    const auto swap = [&](bool (*replace)(std::string_view, std::string_view), std::string_view text) {
        const std::string beside = p::temp_sibling(target);
        JAGE_CHECK(p::write_text(beside, text));
        flushes = 0;
        JAGE_CHECK(replace(beside, target) && !p::exists(beside));
        std::string now;
        JAGE_CHECK(p::read_text(target, now) && now == text);
        return flushes.load();
    };
    p::detail::set_flush_pause([](void* user, std::string_view) { ++*static_cast<std::atomic<int>*>(user); }, &flushes);
    const int first = swap(p::replace_file, "one"), second = swap(p::replace_flushed_file, "two");
    p::detail::set_flush_pause(nullptr, nullptr);
    JAGE_CHECK(first == 1 && second == 0);
    JAGE_CHECK(!p::replace_flushed_file(root.child("missing.tmp"), target) && p::exists(target));
}

JAGE_TEST(file, remove_empty_directory_removes_only_real_empty_directories) {
    const jage::test::TempDir root("platform-remove-empty-dir");
    const std::string empty_dir = root.child("empty_\xC3\xA4");
    JAGE_CHECK(p::create_directories(empty_dir));
    JAGE_CHECK(p::remove_empty_directory(empty_dir));
    JAGE_CHECK(!p::exists(empty_dir));

    const std::string nonempty = root.child("nonempty");
    JAGE_CHECK(p::create_directories(nonempty) && p::write_text(p::join(nonempty, "a.txt"), "x"));
    JAGE_CHECK(!p::remove_empty_directory(nonempty) && p::exists(p::join(nonempty, "a.txt")));

    const std::string link_target = root.child("target");
    const std::string link_dir = root.child("link_dir");
    JAGE_CHECK(p::create_directories(link_target) && p::create_directory_link(link_target, link_dir));
    JAGE_CHECK(!p::remove_empty_directory(link_dir));
    JAGE_CHECK(!p::remove_empty_directory(link_dir + "/"));
    JAGE_CHECK(p::is_link(link_dir) && p::is_directory(link_target));

#if !defined(_WIN32)
    const std::string dangling_holder = root.child("dangling_holder");
    const std::string dangling = p::join(dangling_holder, "dangling");
    JAGE_CHECK(p::create_directories(dangling_holder));
    JAGE_CHECK(p::create_symlink(root.child("does_not_exist"), dangling));
    JAGE_CHECK(!p::remove_empty_directory(dangling_holder));
    JAGE_CHECK(p::is_link(dangling));
#endif

    const std::string mount_root = p::normalize(root.child("ro_mount"));
    p::mount(mount_root, std::make_shared<FixedTree>());
    JAGE_CHECK(!p::remove_empty_directory(p::join(mount_root, "sub")));
    p::unmount(mount_root);
}

JAGE_TEST(time, clocks_advance_and_format) {
    jage::test::timing_bound("platform.time a 2 ms sleep", jage::test::Bound::Below, 500, "ms", [&] {
        const auto a = p::monotonic_ns();
        p::sleep_ns(2000000);
        const auto b = p::monotonic_ns();
        JAGE_CHECK(b - a >= 2000000);
        return static_cast<double>(b - a) / 1e6;
    });
    // a preempted wake overshoots by the scheduler's choice (run 13088, ctest -j 4 on a loaded M1), so the precision is the best of five
    jage::test::timing_bound("platform.time sleep_precise_ns of 3 ms", jage::test::Bound::Below, 20, "ms (the best of five)", [&] {
        std::int64_t best = 1000000000;
        for (int i = 0; i < 5 && best >= 20000000; ++i) {
            const auto c = p::monotonic_ns();
            p::sleep_precise_ns(3000000);
            const auto d = p::monotonic_ns();
            JAGE_CHECK(d - c >= 3000000);
            best = std::min<std::int64_t>(best, d - c);
        }
        return static_cast<double>(best) / 1e6;
    });
    char buf[21];
    p::format_utc(1791911104000000000LL, buf);
    JAGE_CHECK(std::strcmp(buf, "2026-10-13T17:05:04Z") == 0);
    char local[20];
    p::format_local(1791911104000000000LL, local);  // a time zone shifts whole minutes, so the seconds stay
    JAGE_CHECK(std::strlen(local) == 19 && local[10] == 'T' && std::strcmp(local + 17, "04") == 0);
    JAGE_CHECK(p::wall_ns() > 1700000000000000000LL);
}

// The thread CPU clock counts what the calling thread ran: sleeping and another thread's work are not its time, whatever else loads the machine.
JAGE_TEST(time, thread_cpu_counts_only_the_calling_threads_work) {
    // the CPU clock under test: a clock that returned wall time fails these on every host, so they are asserted once, always
    const std::int64_t asleep = p::thread_cpu_ns();
    p::sleep_ns(30'000'000);
    jage::test::hang_guard("platform.time CPU time of a 30 ms sleep", static_cast<double>(p::thread_cpu_ns() - asleep) / 1e6, 10, "ms");
    std::atomic<bool> worked{false};
    std::thread worker([&] {
        const std::int64_t t = p::thread_cpu_ns();
        while (p::thread_cpu_ns() - t < 30'000'000) {}
        worked.store(true);
    });
    const std::int64_t before = p::thread_cpu_ns();
    worker.join();
    JAGE_CHECK(worked.load());
    jage::test::hang_guard("platform.time CPU time of another thread's 30 ms of work", static_cast<double>(p::thread_cpu_ns() - before) / 1e6, 10, "ms");
    const std::int64_t wall = p::monotonic_ns(), cpu = p::thread_cpu_ns();
    while (p::thread_cpu_ns() - cpu < 20'000'000) {}
    JAGE_CHECK(p::monotonic_ns() - wall >= 19'000'000);  // 20 ms of work takes at least that much of the wall clock
}

JAGE_TEST(time, paced_short_sleeps_are_not_coalesced) {
    // eight 12 ms frame-pacing sleeps (96 ms requested) must not be stretched into hundreds of ms by OS timer coalescing
    jage::test::timing_bound("platform.time eight 12 ms sleeps", jage::test::Bound::Below, 200, "ms", [] {
        const std::int64_t t0 = p::monotonic_ns();
        for (int i = 0; i < 8; ++i) p::sleep_ns(12'000'000);
        const std::int64_t elapsed = p::monotonic_ns() - t0;
        JAGE_CHECK(elapsed >= 96'000'000);
        return static_cast<double>(elapsed) / 1e6;
    });
}

JAGE_TEST(time, concurrent_sleeps_all_wake) {
    static std::atomic<int> finished{0};
    finished.store(0);
    for (int t = 0; t < 8; ++t) {
        p::ThreadHandle h;
        JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, 256 * 1024, [](void*) {
            for (int i = 0; i < 100; ++i) p::sleep_ns(1'000'000);
            finished.fetch_add(1);
        }, nullptr, h));
        p::detach_thread(h);
    }
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000LL;
    while (finished.load() < 8 && p::monotonic_ns() < until) p::yield_thread();  // no sleep here: it is what is tested
    JAGE_CHECK(finished.load() == 8);
}

JAGE_TEST(thread, ids_names_and_counts) {
    JAGE_CHECK(p::hardware_threads() >= 1);
    const auto main_id = p::current_thread_id();
    std::uint64_t other = 0;
    jage::test::Thread t([&] {
        p::set_current_thread_name("jage-worker-00");
        other = p::current_thread_id();
        (void)p::set_current_thread_priority(p::ThreadPriority::High);
        (void)p::set_current_thread_affinity(0);
        p::yield_thread();
    });
    t.join();
    JAGE_CHECK(other != 0 && other != main_id);
}

#if defined(__APPLE__)
namespace {
int apple_current_base_priority() {
    thread_extended_info_data_t info{};
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    const mach_port_t self = ::mach_thread_self();
    int base = -1;
    if (::thread_info(self, THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info), &count) == KERN_SUCCESS) base = info.pth_priority;
    (void)::mach_port_deallocate(::mach_task_self(), self);
    return base;
}

template <class Fn>
void run_unjoined_thread(Fn&& fn) {
    std::atomic<bool> done{false};
    jage::test::Thread t([&] {
        fn();
        done.store(true, std::memory_order_release);
    });
    // wait before joining: pthread_join raises a lower-priority thread to the joiner's priority while it waits
    while (!done.load(std::memory_order_acquire)) p::sleep_ns(100'000);
    t.join();
}

int apple_base_priority_of_a_fresh_thread() {
    int base = -1;
    run_unjoined_thread([&] { base = apple_current_base_priority(); });
    return base;
}
}  // namespace
#endif

// Each level takes effect or the call says it did not (manual 04, "Thread priorities"): Linux and Android read the thread's nice back.
JAGE_TEST(thread, a_priority_takes_effect_or_the_call_reports_the_refusal) {
#if defined(__linux__)
#if defined(__ANDROID__)
    const int start = 0;
#else
    errno = 0;
    const int start = ::getpriority(PRIO_PROCESS, 0);
    JAGE_CHECK(errno == 0);
#endif
    jage::test::Thread t([&] {
        const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
        struct Step { p::ThreadPriority level; int offset; };
        const Step steps[] = {{p::ThreadPriority::Normal, 0}, {p::ThreadPriority::Low, 10}, {p::ThreadPriority::Normal, 0},
                              {p::ThreadPriority::High, -4}, {p::ThreadPriority::TimeCritical, -19}, {p::ThreadPriority::Low, 10}};
        for (const Step& s : steps) {
            const int before = ::getpriority(PRIO_PROCESS, tid);
            const bool set = p::set_current_thread_priority(s.level);
            const int after = ::getpriority(PRIO_PROCESS, tid), want = std::clamp(start + s.offset, -20, 19);
            std::printf("    level %d: nice %d -> %d, wanted %d, %s\n", static_cast<int>(s.level), before, after, want, set ? "set" : "refused");
            if (set) JAGE_CHECK(after == want);
            else JAGE_CHECK(after == before && want < before);  // only a smaller nice needs a privilege
        }
    });
    t.join();
#elif defined(_WIN32)
    jage::test::Thread t([&] {
        const int want[] = {THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_TIME_CRITICAL};
        for (int level = 0; level < 4; ++level)
            JAGE_CHECK(p::set_current_thread_priority(static_cast<p::ThreadPriority>(level)) && ::GetThreadPriority(::GetCurrentThread()) == want[level]);
    });
    t.join();
#elif defined(__APPLE__)
    // a process under a QoS clamp (a launchd agent's default) holds a default thread below 31 and refuses Low, High and TimeCritical
    const int default_base = apple_base_priority_of_a_fresh_thread();
    const bool clamped = default_base < 31;
    std::printf("    a default thread here: base priority %d%s\n", default_base, clamped ? ", clamped" : "");
    run_unjoined_thread([&] {
        qos_class_t qos = QOS_CLASS_UNSPECIFIED;
        int relative = 0;
        const bool set = p::set_current_thread_priority(p::ThreadPriority::Low);
        const int base = apple_current_base_priority();
        JAGE_CHECK(set != clamped);
        JAGE_CHECK(::pthread_get_qos_class_np(::pthread_self(), &qos, &relative) == 0 && qos == QOS_CLASS_UTILITY);
        if (clamped) JAGE_CHECK(base == default_base);
        else JAGE_CHECK(base < default_base);
    });
    run_unjoined_thread([&] {
        qos_class_t qos = QOS_CLASS_UNSPECIFIED;
        int relative = 0;
        const bool set = p::set_current_thread_priority(p::ThreadPriority::High);
        JAGE_CHECK(set != clamped);
        JAGE_CHECK(::pthread_get_qos_class_np(::pthread_self(), &qos, &relative) == 0 && qos == QOS_CLASS_USER_INTERACTIVE);
    });
    // a Low thread joined concurrently pins the ceiling read: still reports Low set when unclamped, and refused when clamped
    bool joined_low_set = false;
    jage::test::Thread joined_low([&] {
        p::sleep_ns(2'000'000);
        joined_low_set = p::set_current_thread_priority(p::ThreadPriority::Low);
    });
    joined_low.join();
    JAGE_CHECK(joined_low_set != clamped);
    // one QoS thread steps Low -> Normal -> High -> Low -> Normal without opting out of QoS
    run_unjoined_thread([&] {
        const p::ThreadPriority seq[] = {p::ThreadPriority::Low, p::ThreadPriority::Normal, p::ThreadPriority::High, p::ThreadPriority::Low, p::ThreadPriority::Normal};
        const qos_class_t want_qos[] = {QOS_CLASS_UTILITY, QOS_CLASS_DEFAULT, QOS_CLASS_USER_INTERACTIVE, QOS_CLASS_UTILITY, QOS_CLASS_DEFAULT};
        for (int i = 0; i < 5; ++i) {
            const bool set = p::set_current_thread_priority(seq[i]);
            const int base = apple_current_base_priority();
            qos_class_t qos = QOS_CLASS_UNSPECIFIED;
            int relative = 0;
            JAGE_CHECK(::pthread_get_qos_class_np(::pthread_self(), &qos, &relative) == 0 && qos == want_qos[i]);
            if (seq[i] == p::ThreadPriority::Normal) JAGE_CHECK(set && base == default_base);
            else if (clamped) JAGE_CHECK(!set && base == default_base);
            else if (seq[i] == p::ThreadPriority::Low) JAGE_CHECK(set && base < default_base);
            else JAGE_CHECK(set && base > default_base);
        }
    });
    // under nice 19 or an inherited nice 20 Low drops below default and High and TimeCritical rise above it; under the utility clamp all stay at 20 and say so
    const std::string_view niced_args[] = {"niced-priorities"};
    const std::string exe = p::executable_path();
    const std::string_view clamped_args[] = {"-c", "utility", exe, "niced-priorities"};
    const std::string_view max_niced_args[] = {"-n", "40", exe, "niced-priorities"};
    for (int run = 0; run < 3; ++run) {
        p::ProcessResult r;
        if (run == 0) JAGE_CHECK(p::run_process(p::ProgramClass::Engine, exe, niced_args, r) && r.exit_code == 0);
        else if (run == 1) JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/sbin/taskpolicy", clamped_args, r) && r.exit_code == 0);
        else JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "/usr/bin/nice", max_niced_args, r) && r.exit_code == 0);
        int niceness = 0, base = 0, low = 0, low_set = 0, normal = 0, normal_set = 0, high = 0, high_set = 0, critical = 0, critical_set = 0;
        JAGE_CHECK(std::sscanf(r.stdout_text.c_str(), "nice %d default %d low %d set %d normal %d set %d high %d set %d timecritical %d set %d", &niceness, &base, &low, &low_set,
                               &normal, &normal_set, &high, &high_set, &critical, &critical_set) == 10);
        const char* tag = run == 0 ? "" : (run == 1 ? "taskpolicy -c utility: " : "nice -n 40: ");
        std::printf("    %s%s", tag, r.stdout_text.c_str());
        JAGE_CHECK(niceness >= 19 && base > 0);
        if (run == 2) JAGE_CHECK(niceness == 20);
        JAGE_CHECK(low_set == (low < base ? 1 : 0));
        JAGE_CHECK(normal_set == 1 && normal == base);
        JAGE_CHECK(high_set == (high > 31 ? 1 : 0) && critical_set == (critical > 31 ? 1 : 0));
        if (run == 1 || clamped) JAGE_CHECK(base < 31 && low_set == 0 && high_set == 0 && critical_set == 0);
        else JAGE_CHECK(low < base && high > base && critical > base);
    }
    // a thread already on a policy priority keeps the policy mapping for every level, and under nice refuses Normal, High and TimeCritical
    const bool niced = ::getpriority(PRIO_PROCESS, 0) > 0;
    run_unjoined_thread([&] {
        int policy = 0;
        sched_param init{};
        JAGE_CHECK(::pthread_getschedparam(::pthread_self(), &policy, &init) == 0);
        const int lo = ::sched_get_priority_min(policy), hi = ::sched_get_priority_max(policy);
        init.sched_priority = (lo + hi) / 2;
        JAGE_CHECK(::pthread_setschedparam(::pthread_self(), policy, &init) == 0);
        for (int level = 0; level < 4; ++level) {
            sched_param before{}, sp{};
            JAGE_CHECK(::pthread_getschedparam(::pthread_self(), &policy, &before) == 0);
            const bool set = p::set_current_thread_priority(static_cast<p::ThreadPriority>(level));
            const int base = apple_current_base_priority();
            JAGE_CHECK(::pthread_getschedparam(::pthread_self(), &policy, &sp) == 0);
            const int want[] = {lo, (lo + hi) / 2, (lo + 3 * hi) / 4, hi};
            if (niced && level >= 1) JAGE_CHECK(!set && sp.sched_priority == before.sched_priority);
            else if (clamped && level != 1) JAGE_CHECK(!set);
            else JAGE_CHECK(set && sp.sched_priority == want[level]);
            if (!clamped && level == 0) JAGE_CHECK(base < default_base);
        }
    });
#else
    std::printf("    an external platform's mapping is tested in its port\n");
#endif
}

namespace {
struct StackProbe { std::size_t top = 0, deeper = 0, mapped = 0; };
#if defined(__linux__)
// Mapped bytes from the start of the mapping holding `addr` up to `addr`, from /proc/self/maps; 0 when unreadable.
std::size_t mapped_below(const void* addr) {
    std::FILE* maps = std::fopen("/proc/self/maps", "r");
    if (maps == nullptr) return 0;
    const auto a = reinterpret_cast<std::uintptr_t>(addr);
    std::size_t result = 0;
    char line[512];
    while (std::fgets(line, sizeof line, maps) != nullptr) {
        unsigned long long lo = 0, hi = 0;
        if (std::sscanf(line, "%llx-%llx", &lo, &hi) == 2 && a >= lo && a < hi) { result = static_cast<std::size_t>(a - lo); break; }
    }
    std::fclose(maps);
    return result;
}
#endif
void touch(char* p) { p[0] = 1; p[16 * 1024 - 1] = 2; }
void (*volatile g_touch)(char*) = &touch;
// burns 16 KiB of stack (the buffer escapes, so the compiler keeps it) and reports what is left there
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
__attribute__((noinline, no_sanitize("address")))  // the pad must be on the real stack, not on ASan's fake one
#endif
std::size_t remaining_in_deeper_frame() {
    char pad[16 * 1024];
    g_touch(pad);
    return p::current_thread_stack_remaining() + static_cast<std::size_t>(pad[0] - 1);
}
void probe_stack(void* arg) {
    auto* sp = static_cast<StackProbe*>(arg);
    sp->top = p::current_thread_stack_remaining();
    sp->deeper = remaining_in_deeper_frame();
#if defined(__linux__)
    sp->mapped = mapped_below(__builtin_frame_address(0));
#endif
}
}  // namespace

JAGE_TEST(thread, stack_remaining_follows_the_real_stack_of_each_thread) {
    // the main thread has the 8 MB every platform gets, less what the test runner used so far
    JAGE_CHECK(p::current_thread_stack_remaining() > std::size_t{1} << 20);
    for (const std::size_t size : {std::size_t{256} << 10, std::size_t{1} << 20, std::size_t{4} << 20}) {
        StackProbe sp;
        JAGE_CHECK(p::run_on_thread_with_stack(size, &probe_stack, &sp));
#if defined(__linux__)
        // glibc reuses cached thread stacks, so the bound is the kernel mapping of this stack, not the request.
        JAGE_CHECK(sp.mapped > 0 && sp.top > 0 && sp.top <= sp.mapped);
#else
        JAGE_CHECK(sp.top > 0 && sp.top <= size + (64u << 10));  // inside the thread's own stack (macOS adds a few KiB to the request)
#endif
        JAGE_CHECK(sp.top + (size >> 2) > size);                // and most of it is still there at the top of the thread
        JAGE_CHECK(sp.deeper + 12 * 1024 < sp.top);  // a deeper frame sees less
    }
}

namespace {
void note_stack(void* arg) { *static_cast<std::size_t*>(arg) = p::current_thread_stack_remaining(); }
// more than the smallest stacks in use, so every small thread and tied child of this program starts beside it
constinit thread_local std::array<std::uint8_t, std::size_t{96} << 10> t_large{};
}  // namespace

// Bug: with more thread-local storage than its 64 KB stack the thread that ends a tied jage with its starter never started on Linux.
JAGE_TEST(thread, a_small_stack_holds_beside_large_thread_local_storage) {
    t_large[0] = 1;
    std::size_t seen = 0;
    p::ThreadHandle h;
    JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{64} << 10, [](void* arg) { note_stack(arg); t_large[1] = 2; }, &seen, h));
    p::join_thread(h);
    JAGE_CHECK(seen > std::size_t{48} << 10);
    JAGE_CHECK(t_large[0] == 1 && t_large[1] == 0);
}

JAGE_TEST(thread, started_threads_have_the_stack_they_were_asked_for) {
    // every job-system worker is started like this, with the same size on every platform
    std::size_t seen = 0;
    p::ThreadHandle h;
    JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, p::kJobWorkerStackBytes, &note_stack, &seen, h));
    JAGE_CHECK(h.joinable);
    p::join_thread(h);
    JAGE_CHECK(!h.joinable);
#if defined(__linux__)
    // glibc may hand back a larger cached block than asked for, so Linux has a lower bound only (the descriptor sits at the top)
    JAGE_CHECK(seen > p::kJobWorkerStackBytes - (std::size_t{256} << 10));
#else
    JAGE_CHECK(seen > p::kJobWorkerStackBytes - (std::size_t{256} << 10) && seen <= p::kJobWorkerStackBytes + (std::size_t{64} << 10));
#endif
}

const std::int64_t g_static_init_ns = p::monotonic_ns();

JAGE_TEST(process, the_process_start_is_the_kernels_before_the_static_initialisers) {
    const std::int64_t start = p::process_start_ns();
    JAGE_CHECK(start < g_static_init_ns);
    jage::test::hang_guard("platform.process the kernel's start of the process before its static initialisers", static_cast<double>(g_static_init_ns - start) / 1e9, 600, "s");
    JAGE_CHECK(p::process_start_ns() == start);
}

// a child's environment is its own: a replaced and an added variable reach it beside the inherited ones, and this process keeps what it had
// With JAGE_TEST_STARTS_DIR set, each start appends the starter's command line and the program to <dir>/<pid>.txt (manual 04).
JAGE_TEST(process, a_start_names_its_program_in_the_starts_folder) {
    std::string before;
    const bool had = p::get_env("JAGE_TEST_STARTS_DIR", before);
    jage::test::TempDir dir("starts");
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::string_view args[] = {"/c", "exit 0"};
#else
    const std::string shell = "sh";
    const std::string_view args[] = {"-c", "exit 0"};
#endif
    p::ProcessResult r;
    JAGE_CHECK(p::set_env("JAGE_TEST_STARTS_DIR", dir.path()));
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0);
    p::Process started;
    JAGE_CHECK(started.start(p::ProgramClass::Toolchain, shell, args));
    (void)started.wait(10000);
    JAGE_CHECK(had ? p::set_env("JAGE_TEST_STARTS_DIR", before) : p::unset_env("JAGE_TEST_STARTS_DIR"));
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0);
    std::string text;
    JAGE_CHECK(p::read_text(p::join(dir.path(), std::to_string(p::current_process_id()) + ".txt"), text));
    JAGE_CHECK(text.find(p::process_arguments().front() + "\x1f") == 0 && text.find("\t" + shell + "\n") != std::string::npos);
    std::size_t lines = 0;
    for (const char c : text) lines += c == '\n' ? 1 : 0;
    JAGE_CHECK(lines == 2);
}

// A child of an MCP call ran wherever this process ran, found its program on any PATH entry and carried no confinement.
JAGE_TEST(process, a_child_of_an_mcp_call_starts_from_an_absolute_path_entry_in_its_folder_and_carries_jage_confine) {
    const jage::test::TempDir inside("confine-inside");
#if !defined(_WIN32)
    const jage::test::TempDir planted("confine-planted");
#endif
    const std::string name(p::file_name(inside.path()));
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::string_view args[] = {"/c", "cd & echo %JAGE_CONFINE%"};
#else
    const std::string shell = "sh";
    const std::string_view args[] = {"-c", "pwd; echo $JAGE_CONFINE"};
#endif
    {
        const p::ConfinementScope confined({{inside.path()}, {}});
        JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0);
        JAGE_CHECK(r.stdout_text.find(name) != r.stdout_text.rfind(name));  // the working folder and the variable both name it
        JAGE_CHECK(r.stdout_text.find("folders") != std::string::npos);
        JAGE_CHECK(!p::run_process(p::ProgramClass::Engine, std::string("bin") + "/" + shell, args, r) && r.stderr_text.find("relative to the working folder") != std::string::npos);
#if !defined(_WIN32)
        // a program on a relative PATH entry only is not found
        const std::string_view mode[] = {"+x", "jage-confine-probe"};
        {
            const p::CallMarksScope users{p::CallMarks{}};
            JAGE_CHECK(p::write_text(p::join(planted.path(), "jage-confine-probe"), "#!/bin/sh\nset -eu\necho planted\n"));
            JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "chmod", mode, r, planted.path()) && r.exit_code == 0);
        }
        std::string path;
        JAGE_CHECK(p::get_env("PATH", path));
        const std::string here = p::current_directory();
        const auto enter = [](std::string_view folder) {
            const p::CallMarksScope users{p::CallMarks{}};
            return p::set_current_directory(folder);
        };
        JAGE_CHECK(!p::set_current_directory(planted.path()));
        JAGE_CHECK(enter(planted.path()) && p::set_env("PATH", ".:" + path));
        const std::string_view none[] = {""};
        JAGE_CHECK(!p::run_process(p::ProgramClass::Toolchain, "jage-confine-probe", std::span<const std::string_view>(none, 0), r) && r.stderr_text.find("on no absolute entry of PATH") != std::string::npos);
        // a link to a program on an absolute entry is one, as sh is on Linux
        JAGE_CHECK(::symlink("jage-confine-probe", p::join(planted.path(), "jage-confine-link").c_str()) == 0 && p::set_env("PATH", planted.path() + ":" + path));
        JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "jage-confine-link", std::span<const std::string_view>(none, 0), r) && r.stdout_text == "planted\n");
        JAGE_CHECK(p::set_env("PATH", path) && enter(here));
#endif
    }
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.stdout_text.find(name) == std::string::npos);
}

// The value stays on the one line cmd.exe keeps and reads back as the folders it was made from.
JAGE_TEST(process, jage_confine_is_one_line_and_reads_back) {
    const p::Confinement given{{"/pro\"ject", "C:\\work\\new"}, {"/gr\xC3\xBC\xC3\x9F" "e"}};
    const std::string value = p::confinement_value(given);
    JAGE_CHECK(value.find_first_of("\r\n") == std::string::npos);
    jage::core::json::Value doc;
    jage::core::json::ParseError why;
    JAGE_CHECK(jage::core::json::parse(value, doc, why));
    const auto same = [&](std::string_view key, const std::vector<std::string>& folders) {
        const jage::core::json::Value* list = doc.find(key);
        if (list == nullptr || list->as_array().size() != folders.size()) return false;
        for (std::size_t i = 0; i < folders.size(); ++i)
            if (list->as_array()[i].as_string() != folders[i]) return false;
        return true;
    };
    JAGE_CHECK(same("folders", given.folders) && same("read", given.read));
    // a server started with --no-code hands it on, and a nested call opens nothing its outer one closed
    JAGE_CHECK(doc.find("no_code") == nullptr && p::confinement_value({{"/project"}, {}, true}).find("\"no_code\":true") != std::string::npos);
    const p::ConfinementScope closed({{"/project"}, {}, true});
    const p::ConfinementScope inner({{"/project"}, {}});
    JAGE_CHECK(p::confinement() != nullptr && p::confinement()->no_code);
}

#if defined(_WIN32)
namespace {
// an app execution alias at `path` as the Store writes one, naming `program`
bool store_alias(const std::string& path, std::wstring_view program) {
    std::wstring strings = L"none";
    for (const std::wstring_view s : {std::wstring_view(L"none!App"), program, std::wstring_view(L"0")}) (strings += L'\0') += s;
    strings += L'\0';
    const DWORD tag = 0x8000001Bu, version = 3;
    const WORD length = static_cast<WORD>(sizeof version + strings.size() * sizeof(wchar_t));
    std::vector<std::uint8_t> data(8u + length);
    std::memcpy(data.data(), &tag, sizeof tag);
    std::memcpy(data.data() + 4, &length, sizeof length);
    std::memcpy(data.data() + 8, &version, sizeof version);
    std::memcpy(data.data() + 12, strings.data(), strings.size() * sizeof(wchar_t));
    const HANDLE h = ::CreateFileW(std::filesystem::path(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    const bool ok = ::DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, data.data(), static_cast<DWORD>(data.size()), nullptr, 0, &got, nullptr) != 0;
    ::CloseHandle(h);
    return ok;
}
}  // namespace
#endif

// On Windows a program that is a link on PATH, as winget and the Store place them, was on no entry for a child of an MCP call.
JAGE_TEST(process, a_child_of_an_mcp_call_starts_a_linked_program_and_never_one_linked_into_its_write_folders) {
    const jage::test::TempDir inside("confine-linked"), planted("confine-links");
    std::string path, system;
    JAGE_CHECK(p::get_env("PATH", path));
#if defined(_WIN32)
    const p::tests::HeldPrivilege privilege(L"SeCreateSymbolicLinkPrivilege");
    JAGE_CHECK(p::get_env("SystemRoot", system));
    const std::string shell = system + "/System32/cmd.exe", ending = ".exe", separator = ";";
    const std::string_view args[] = {"/c", "echo linked"};
#else
    const std::string shell = "/bin/sh", ending, separator = ":";
    const std::string_view args[] = {"-c", "echo linked"};
#endif
    const auto at = [&](std::string_view name) { return p::join(planted.path(), std::string(name) + ending); };
    bool links = p::create_symlink(shell, at("jage-link"));
#if defined(_WIN32)
    if (!links) {
        std::printf("    this account makes no symbolic links: a hard link stands in\n");
        JAGE_CHECK(::CreateHardLinkW(std::filesystem::path(at("jage-link")).c_str(), std::filesystem::path(shell).c_str(), nullptr) != 0);
    }
#endif
    const std::string own = p::join(inside.path(), "own" + ending);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(shell, bytes) && p::write_file(own, bytes) && p::create_directories(at("jage-folder")));
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(own.c_str(), 0755) == 0);
#endif
    if (links) {
        JAGE_CHECK(p::create_symlink(own, at("jage-inside")) && p::create_symlink(inside.path(), at("jage-folder-link")));
        // the caller could point the link it passes elsewhere
        JAGE_CHECK(p::create_symlink(shell, p::join(inside.path(), "hop" + ending)) && p::create_symlink(p::join(inside.path(), "hop" + ending), at("jage-hop")));
        JAGE_CHECK(p::create_symlink(p::join(planted.path(), "nothing"), at("jage-dangling")));
        // a folder link on the way whose own way passes a link in the write folder
        JAGE_CHECK(p::create_symlink(p::parent_path(shell), p::join(inside.path(), "bin")) && p::create_symlink(p::join(inside.path(), "bin"), p::join(planted.path(), "cur")));
        JAGE_CHECK(p::create_symlink(p::join(planted.path(), "cur/" + std::string(p::file_name(shell))), at("jage-folder-hop")));
        // a target with '..' behind a PATH entry that is a folder link: '..' is the parent on disk
        JAGE_CHECK(p::create_directories(p::join(planted.path(), "real/bin")) && p::create_directories(p::join(planted.path(), "real/lib")) && p::create_directories(p::join(planted.path(), "l")));
        JAGE_CHECK(p::create_symlink(p::join(planted.path(), "real/bin"), p::join(planted.path(), "l/bin")));
        for (const std::string_view name : {"jage-parent", "jage-parent-hop"})
            JAGE_CHECK(p::create_symlink("../lib/" + std::string(name) + ending, p::join(planted.path(), "real/bin/" + std::string(name) + ending)));
        JAGE_CHECK(p::create_symlink(shell, p::join(planted.path(), "real/lib/jage-parent" + ending)));
        JAGE_CHECK(p::create_symlink(p::join(inside.path(), "hop" + ending), p::join(planted.path(), "real/lib/jage-parent-hop" + ending)));
#if defined(_WIN32)
        // a target without a drive is on the link's own drive, which need not be SystemRoot's
        JAGE_CHECK(p::write_file(p::join(planted.path(), "program.exe"), bytes));
        JAGE_CHECK(p::create_symlink(p::join(p::resolved_path(inside.path()), "hop.exe").substr(2), at("jage-rooted-hop")));
        JAGE_CHECK(p::create_symlink(p::resolved_path(p::join(planted.path(), "program.exe")).substr(2), at("jage-rooted")));
#endif
    }
#if defined(_WIN32)
    const bool stale = store_alias(at("jage-stale"), L"C:\\Program Files\\WindowsApps\\none\\none.exe");
    if (!stale) std::printf("    this account makes no Store alias\n");
#endif
    // plain executable reached through a folder link (inside vs outside write folders) and letter-case variants
    const std::string real_shell = p::resolved_path(shell);
    const std::string plain_dir = p::join(inside.path(), "plain-dir");
    const std::string ok_dir = p::join(planted.path(), "ok-dir");
    const bool dir_links = !real_shell.empty() && p::create_directory_link(p::parent_path(real_shell), plain_dir) && p::create_directory_link(p::parent_path(real_shell), ok_dir);
    JAGE_CHECK(dir_links);
    const std::string via_write_dir = p::join(plain_dir, std::string(p::file_name(real_shell)));
    std::string via_ok_dir = p::join(ok_dir, std::string(p::file_name(real_shell)));
#if defined(_WIN32)
    std::replace(via_ok_dir.begin(), via_ok_dir.end(), '/', '\\');  // cmd.exe reads the "/c" of its own name as an option
#endif
#if defined(_WIN32) || defined(__APPLE__)
    const std::string lower_write = p::join(inside.path(), "game");
    const std::string upper_write = p::join(inside.path(), "GAME");
    JAGE_CHECK(p::create_directories(lower_write) && p::create_directory_link(p::parent_path(real_shell), p::join(lower_write, "l")));
    const std::string lower_own = p::join(lower_write, "own" + ending);
    JAGE_CHECK(p::write_file(lower_own, bytes));
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(lower_own.c_str(), 0755) == 0);
#endif
    const bool case_folds = p::exists(upper_write);
    const std::string via_upper_link = p::join(upper_write, "l/" + std::string(p::file_name(real_shell)));
    const std::string via_upper_own = p::join(upper_write, "own" + ending);
#endif
    p::ProcessResult r;
    JAGE_CHECK(p::set_env("PATH", planted.path() + separator + p::join(planted.path(), "l/bin") + separator + inside.path() + separator + path));
    {
        const p::ConfinementScope confined({{inside.path()}, {}});
        const bool started = p::run_process(p::ProgramClass::Toolchain, "jage-link", args, r) && r.exit_code == 0 && r.stdout_text.starts_with("linked");
        if (!started) std::printf("    %s%s\n", r.stdout_text.c_str(), r.stderr_text.c_str());
        JAGE_CHECK(started);
        for (const std::string_view name : {"jage-folder", "jage-folder-link", "jage-dangling", "jage-parent-hop", "jage-folder-hop", "jage-hop", "jage-inside"})
            JAGE_CHECK(!p::run_process(p::ProgramClass::Toolchain, name, args, r) && r.stderr_text.find("on no absolute entry of PATH") != std::string::npos);
        JAGE_CHECK(!links || r.stderr_text.find("leads into a folder the call may write") != std::string::npos);
        JAGE_CHECK(!links || !p::run_process(p::ProgramClass::Toolchain, "hop", args, r));  // a link in a PATH entry the caller writes
        JAGE_CHECK(!links || (p::run_process(p::ProgramClass::Toolchain, "jage-parent", args, r) && r.exit_code == 0 && r.stdout_text.starts_with("linked")));
        if (dir_links) {
            JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, via_ok_dir, args, r) && r.exit_code == 0 && r.stdout_text.starts_with("linked"));
            for (const p::ProgramClass cls : {p::ProgramClass::Toolchain, p::ProgramClass::UserSetting, p::ProgramClass::ProjectBuild})
                JAGE_CHECK(!p::run_process(cls, via_write_dir, args, r) && r.stderr_text.find("lies in or leads into a folder the call may write") != std::string::npos);
#if defined(_WIN32) || defined(__APPLE__)
            if (case_folds) {
                const p::ConfinementScope narrow({{lower_write}, {}});
                for (const p::ProgramClass cls : {p::ProgramClass::Toolchain, p::ProgramClass::UserSetting, p::ProgramClass::ProjectBuild}) {
                    JAGE_CHECK(!p::run_process(cls, via_upper_link, args, r) && r.stderr_text.find("lies in or leads into a folder the call may write") != std::string::npos);
                    JAGE_CHECK(!p::run_process(cls, via_upper_own, args, r) && r.stderr_text.find("lies in or leads into a folder the call may write") != std::string::npos);
                }
            }
#endif
        }
#if defined(_WIN32)
        JAGE_CHECK(!links || !p::run_process(p::ProgramClass::Toolchain, "jage-rooted-hop", args, r));
        JAGE_CHECK(!links || (p::run_process(p::ProgramClass::Toolchain, "jage-rooted", args, r) && r.exit_code == 0 && r.stdout_text.starts_with("linked")));
        JAGE_CHECK(!stale || (!p::run_process(p::ProgramClass::Toolchain, "jage-stale", args, r) && r.stderr_text.find("on no absolute entry of PATH") != std::string::npos));
#endif
        const std::string here = p::current_directory();
        {
            const p::CallMarksScope person{p::CallMarks{}};  // the call itself enters no folder outside its own
            JAGE_CHECK(p::set_current_directory(planted.path()) && p::set_env("PATH", "." + separator + separator + path));
        }
        JAGE_CHECK(!p::run_process(p::ProgramClass::Toolchain, "jage-link", args, r) && r.stderr_text.find("on no absolute entry of PATH") != std::string::npos);
        JAGE_CHECK(p::set_current_directory(here));
#if defined(_WIN32)
        std::string local;
        const bool alias = p::get_env("LOCALAPPDATA", local) && p::exists(local + "/Microsoft/WindowsApps/winget.exe");
        if (!alias) std::printf("    no Store alias for winget in this account\n");
        const std::string_view version[] = {"--version"};
        JAGE_CHECK(!alias || p::set_env("PATH", local + "\\Microsoft\\WindowsApps"));
        const bool ran = !alias || (p::run_process(p::ProgramClass::Toolchain, "winget", version, r) && r.exit_code == 0 && r.stdout_text.starts_with("v"));
        if (!ran) std::printf("    winget: exit %d %s%s\n", r.exit_code, r.stdout_text.c_str(), r.stderr_text.c_str());
        JAGE_CHECK(ran);
#endif
    }
    JAGE_CHECK(p::set_env("PATH", path));
}

namespace {
#if defined(_WIN32)
constexpr std::string_view kProgramEnding = ".exe";
#else
constexpr std::string_view kProgramEnding = "";
#endif
// whether a child of a call that writes in `folder` may start `program`, by the check before the start
bool may_start(const std::string& folder, const std::string& program, p::ProgramClass whose = p::ProgramClass::Toolchain) {
    const p::ConfinementScope held({{folder}, {}});
    bool confined = false;
    p::detail::ChildStart start;
    std::string error;
    const bool starts = p::detail::confine_child(whose, program, {}, {}, confined, start, error);
    JAGE_CHECK(confined && (starts || error.find("lies in or leads into a folder the call may write") != std::string::npos));
    return starts;
}
// a file the system would start
bool write_program(const std::string& file) {
#if defined(_WIN32)
    return p::write_text(file, "MZ");
#else
    return p::write_text(file, "#!/bin/sh\nset -eu\nexit 0\n") && ::chmod(file.c_str(), 0755) == 0;
#endif
}
}  // namespace

JAGE_TEST(process, a_program_that_is_not_there_yet_is_held_against_the_write_folders) {
    const jage::test::TempDir inside("confine-soon"), outside("confine-else");
    const std::string name = "soon" + std::string(kProgramEnding), soon = p::join(inside.path(), name);
    for (const p::ProgramClass whose : {p::ProgramClass::Toolchain, p::ProgramClass::UserSetting, p::ProgramClass::ProjectBuild}) {
        JAGE_CHECK(!may_start(inside.path(), soon, whose) && !may_start(inside.path(), p::join(inside.path(), "new/tools/" + name), whose));
        // one missing elsewhere fails at its start, with the start's own reason
        JAGE_CHECK(may_start(inside.path(), p::join(outside.path(), name), whose));
    }
    // also in a write folder that is still to be made, and through a link from elsewhere
    JAGE_CHECK(!may_start(p::join(outside.path(), "made/later"), p::join(outside.path(), "made/later/" + name)));
    JAGE_CHECK(p::create_directories(p::join(outside.path(), "real")) && p::create_directory_link(p::join(outside.path(), "real"), p::join(outside.path(), "link")));
    for (const std::string_view to : {"link/new", "real/new"})
        for (const std::string_view by : {"link/new", "real/new"}) JAGE_CHECK(!may_start(p::join(outside.path(), to), p::join(outside.path(), std::string(by) + "/" + name)));
    JAGE_CHECK(may_start(p::join(outside.path(), "link/new"), p::join(outside.path(), "real/" + name)));
    if (p::create_directory_link(p::join(inside.path(), "later"), p::join(outside.path(), "later"))) JAGE_CHECK(!may_start(inside.path(), p::join(outside.path(), "later/" + name)));
    else std::printf("    no link to a folder that is still to come here\n");
    JAGE_CHECK(write_program(soon) && !may_start(inside.path(), soon));
#if defined(_WIN32)
    JAGE_CHECK(!may_start(inside.path(), p::join(inside.path(), "soon")));
#else
    // whatever its mode says
    for (const ::mode_t mode : {::mode_t{0644}, ::mode_t{0611}, ::mode_t{0600}}) JAGE_CHECK(::chmod(soon.c_str(), mode) == 0 && !may_start(inside.path(), soon));
#endif
}

JAGE_TEST(process, a_way_out_of_a_folder_below_a_write_folder_is_refused_and_one_beside_the_write_folder_starts) {
    const jage::test::TempDir dir("confine-way");
    const std::string project = dir.child("project"), name = "program" + std::string(kProgramEnding), program = dir.child("tools/" + name);
    JAGE_CHECK(p::create_directories(p::join(project, "sub")) && p::create_directories(dir.child("tools")) && p::create_directories(dir.child("far/away")) && write_program(program));
    JAGE_CHECK(may_start(project, program) && may_start(project, p::join(project, "../tools/" + name)));
    const std::string through = p::join(project, "sub/../../tools/" + name);
    const bool linked = p::create_directory_link(dir.child("far/away"), dir.child("link"));
#if defined(_WIN32)
    // Windows folds ".." in the text and passes neither the folder nor the link before it
    JAGE_CHECK(may_start(project, through) && (!linked || may_start(project, dir.child("link/../tools/" + name))));
#else
    JAGE_CHECK(linked && !may_start(project, through));
    JAGE_CHECK(p::create_symlink("../project/sub/../../tools/" + name, dir.child("tools/round")) && !may_start(project, dir.child("tools/round")));
    JAGE_CHECK(p::create_symlink("../project/../tools/" + name, dir.child("tools/beside")) && may_start(project, dir.child("tools/beside")));
#endif
}

JAGE_TEST(process, a_write_folder_counts_under_every_name_it_has) {
    const jage::test::TempDir dir("confine-names");
    const std::string real = p::resolved_path(dir.path()), project = p::join(real, "Project Folder"), other = p::join(real, "PROJECT FOLDER"), own = "own" + std::string(kProgramEnding);
    const std::string tools = p::join(real, "tools");
    JAGE_CHECK(p::create_directories(project) && p::create_directories(tools) && write_program(p::join(project, own)) && write_program(p::join(tools, own)));
    JAGE_CHECK(p::create_directory_link(tools, p::join(project, "l")));
    std::vector<std::string> names = {project};
    if (p::exists(other)) names.push_back(other);
    else JAGE_CHECK(p::create_directories(other) && write_program(p::join(other, own)) && may_start(project, p::join(other, own)));  // a folder of its own where the case tells names apart
#if defined(__APPLE__)
    struct ::statfs volume{};  // the folder below the data volume's own mount point, a second name of it
    if (::statfs("/private/var", &volume) == 0) names.push_back(volume.f_mntonname + project);
#elif defined(_WIN32)
    std::wstring brief(32768, L'\0');
    brief.resize(::GetShortPathNameW(std::filesystem::path(project).c_str(), brief.data(), static_cast<DWORD>(brief.size())));
    if (!brief.empty()) names.push_back(p::normalize(std::filesystem::path(brief).string()));
    names.push_back("//localhost/" + project.substr(0, 1) + "$" + project.substr(2));
    const bool alias = store_alias(p::join(project, "alias.exe"), std::filesystem::path(p::join(tools, own)).make_preferred().wstring());
    if (!alias) std::printf("    this account makes no Store alias\n");
#endif
    for (const std::string& name : names) {
        if (!p::exists(p::join(name, own))) { std::printf("    %s is no name of the folder here\n", name.c_str()); continue; }
        JAGE_CHECK(!may_start(project, p::join(name, own)) && !may_start(project, p::join(name, "l/" + own)) && !may_start(project, p::join(name, "soon" + own)));
#if defined(_WIN32)
        JAGE_CHECK(!alias || !may_start(project, p::join(name, "alias.exe")));
#endif
    }
    JAGE_CHECK(may_start(project, p::join(tools, own)));
}

#if defined(_WIN32)
JAGE_TEST(process, a_store_alias_starts_by_the_program_it_names_which_need_not_open) {
    const jage::test::TempDir dir("confine-alias");
    const std::string project = dir.child("project"), program = dir.child("package/program.exe"), alias = dir.child("alias.exe"), into = dir.child("into.exe");
    JAGE_CHECK(p::create_directories(project) && p::create_directories(dir.child("package")) && write_program(program) && write_program(p::join(project, "own.exe")));
    const auto native = [](const std::string& path) { return std::filesystem::path(path).make_preferred().wstring(); };
    if (!store_alias(alias, native(program)) || !store_alias(into, native(p::join(project, "own.exe")))) { std::printf("    this account makes no Store alias\n"); return; }
    JAGE_CHECK(may_start(project, alias) && !may_start(project, into));
    // the files of a Store package may not be opened by the account that starts them
    UserSid user;
    EXPLICIT_ACCESS_W shut[] = {allow(user.sid, SYNCHRONIZE | FILE_READ_ATTRIBUTES, DENY_ACCESS, TRUSTEE_IS_USER)}, opened[] = {allow(user.sid, GENERIC_ALL, SET_ACCESS, TRUSTEE_IS_USER)};
    JAGE_CHECK(set_entries(program, shut, false));
    const bool closed = p::resolved_path(program).empty();
    if (!closed) std::printf("    the program opens all the same here\n");
    JAGE_CHECK(!closed || may_start(project, alias));
    JAGE_CHECK(set_entries(program, opened, true));
}
#endif

JAGE_TEST(process, the_path_of_a_child_holds_the_entries_whose_way_no_write_folder_has_a_part_in) {
    const jage::test::TempDir dir("confine-path");
    const std::string project = dir.child("project"), tools = dir.child("tools"), beside = p::join(project, "../tools"), through = p::join(project, "sub/../../tools"), missing = dir.child("missing");
    JAGE_CHECK(p::create_directories(p::join(project, "sub")) && p::create_directories(tools));
    JAGE_CHECK(p::create_directory_link(tools, p::join(project, "l")) && p::create_directory_link(p::join(project, "l"), dir.child("cur")));
    std::vector<std::string> given = {tools, project, p::join(project, "sub"), p::join(project, "l"), dir.child("cur"), beside, through, missing, "relative"}, kept = {tools, beside};
#if defined(_WIN32)
    kept.push_back(through);  // Windows folds ".." in the text
#endif
    kept.push_back(missing);
    if (p::create_directory_link(p::join(project, "later"), dir.child("later"))) given.push_back(dir.child("later"));
    const std::string names = dir.child("names"), others = dir.child("others");
    JAGE_CHECK(p::create_directories(names) && p::create_directories(others));
    if (p::create_directory_link(p::join(project, "none"), p::join(names, "link"))) given.push_back(names);
    if (p::create_directory_link(p::join(tools, "none"), p::join(others, "link"))) {
        given.push_back(others);
        kept.push_back(others);
    }
    const auto joined = [](const std::vector<std::string>& entries) {
        std::string out;
#if defined(_WIN32)
        for (const std::string& e : entries) out += (out.empty() ? "" : ";") + e;
#else
        for (const std::string& e : entries) out += (out.empty() ? "" : ":") + e;
#endif
        return out;
    };
    const std::pair<std::string, std::string> environment[] = {{"PATH", joined(given)}};
    const p::ConfinementScope held({{project}, {}});
    bool confined = false;
    p::detail::ChildStart start;
    std::string error, path;
    JAGE_CHECK(p::detail::confine_child(p::ProgramClass::Engine, p::executable_path(), {}, environment, confined, start, error) && confined);
    for (const auto& [name, value] : start.environment) if (name == "PATH") path = value;
    if (path != joined(kept)) std::printf("    %s\n    expected %s\n", path.c_str(), joined(kept).c_str());
    JAGE_CHECK(path == joined(kept));
}

namespace {
#if defined(_WIN32)
constexpr std::string_view kPathSeparator = ";", kShellRuns = "/c";
const std::vector<std::string_view> kSay = {"/c", "echo", "started"};
#else
constexpr std::string_view kPathSeparator = ":", kShellRuns = "-c";
const std::vector<std::string_view> kSay{};
#endif
std::string shell_program() {
#if defined(_WIN32)
    std::string root;
    (void)p::get_env("SystemRoot", root);
    return root + "\\System32\\cmd.exe";
#else
    return "/bin/sh";
#endif
}
// a program that writes "started" when it gets the words of kSay
bool write_starter(const std::string& file) {
#if defined(_WIN32)
    std::vector<std::uint8_t> bytes;
    return p::read_file(shell_program(), bytes) && p::write_file(file, bytes);
#else
    return p::write_text(file, "#!/bin/sh\nset -eu\necho started\n") && ::chmod(file.c_str(), 0755) == 0;
#endif
}
using Variables = std::vector<std::pair<std::string, std::string>>;
// with `only`, the child gets these variables and no other
bool says_started(p::ProgramClass whose, const std::string& program, const std::vector<std::string_view>& args, const Variables& only = {}) {
    p::ProcessResult r;
    return p::run_process(whose, program, args, r, {}, only, !only.empty()) && r.stdout_text.starts_with("started");
}
// whether the shell starts `name`
bool shell_starts(std::string_view name, const Variables& only = {}) {
    std::vector<std::string_view> args = {kShellRuns, name};
    args.insert(args.end(), kSay.begin(), kSay.end());
    return says_started(p::ProgramClass::Toolchain, shell_program(), args, only);
}
#if defined(_WIN32)
bool tool_starts(std::string_view kind, std::string_view name, const Variables& only) {
    std::vector<std::string_view> args = {"start-named", kind, name};
    args.insert(args.end(), kSay.begin(), kSay.end());
    return says_started(p::ProgramClass::Toolchain, p::executable_path(), args, only);
}
#endif
}  // namespace

JAGE_TEST(process_children, a_pause_of_the_watch_counts_as_one_look_without_losing_the_stand_before_it) {
    constexpr std::int64_t tick = 250'000'000, pause = 1'200'000'000'000;
    const p::ProcessWatch watch{"", 300'000};
    p::detail::StepWatch steps(watch, 0);
    const std::string first = "0\tcompile\n", next = first + "1000\tpipeline\n";
    JAGE_CHECK(!steps.stalled(0, first));
    for (int i = 1; i <= 400; ++i) JAGE_CHECK(!steps.stalled(i * tick, first));
    const auto resumed = 400 * tick + pause;
    const bool ended = steps.stalled(resumed, first);
    std::printf("    after 100 s and a 1200 s gap: stalled=%d\n", ended ? 1 : 0);
    JAGE_CHECK(!ended);
    if (!ended) {
        for (int i = 1; i < 799; ++i) JAGE_CHECK(!steps.stalled(resumed + i * tick, first));
        JAGE_CHECK(steps.stalled(resumed + 799 * tick, first));
    }
    const auto changed = resumed + 799 * tick + pause;
    JAGE_CHECK(!steps.stalled(changed, next));
    int looks = 1;
    while (looks <= 1200 && !steps.stalled(changed + looks * tick, next)) ++looks;
    std::printf("    after progress: stalled at look %d of 1200 (250 ms each)\n", looks);
    JAGE_CHECK(looks == 1200);
}

JAGE_TEST(process_children, a_device_wait_keeps_short_delays_and_discounts_a_suspended_poll) {
    for (const std::int64_t poll : {50'000, 1'000'000, 100'000'000}) {
        p::StallClock wait(0, poll);
        JAGE_CHECK(wait.sample(2 * poll) == 2 * poll);
        constexpr std::int64_t resumed = 1'200'000'000'000;
        JAGE_CHECK(wait.sample(resumed) == 3 * poll);
        JAGE_CHECK(wait.sample(resumed + poll) == 4 * poll);
        JAGE_CHECK(wait.sample(resumed + 2 * poll, true) == 0);
    }
}

JAGE_TEST(process_children, a_child_starts_by_name_what_its_path_holds) {
    const jage::test::TempDir inside("children-in"), planted("children-path");
    const std::string ending(kProgramEnding);
    JAGE_CHECK(write_starter(p::join(inside.path(), "jage-here" + ending)) && write_starter(p::join(planted.path(), "jage-there" + ending)));
    Variables only;
    for (const std::string_view name : {"PATH", "PATHEXT", "SystemRoot", "ComSpec"})
        if (std::string value; p::get_env(name, value)) only.emplace_back(name, value);
    JAGE_CHECK(!only.empty() && only.front().first == "PATH");
    only.front().second = planted.path() + std::string(kPathSeparator) + only.front().second;
    const p::ConfinementScope held({{inside.path()}, {}});
    JAGE_CHECK(shell_starts("jage-there", only));
    JAGE_CHECK(!shell_starts("jage-here", only));
#if defined(_WIN32)
    JAGE_CHECK(tool_starts("create", "jage-there", only));
    JAGE_CHECK(!tool_starts("create", "jage-here", only));
    // a project's build finds its own steps, started here or by a jage
    const std::string shell = shell_program();
    JAGE_CHECK(says_started(p::ProgramClass::ProjectBuild, shell, {kShellRuns, "jage-here", "/c", "echo", "started"}, only));
    JAGE_CHECK(says_started(p::ProgramClass::Engine, p::executable_path(), {"start-named", "create", shell, kShellRuns, "jage-here", "/c", "echo", "started"}, only));
    for (const std::string_view kind : {"search", "spawn"})
        std::printf("    %s: %d %d\n", kind.data(), tool_starts(kind, "jage-there", only) ? 1 : 0, tool_starts(kind, "jage-here", only) ? 1 : 0);
#endif
}

// Bug: a build ended a player that stood still for 20 minutes, and nothing said where it stood.
JAGE_TEST(process_children, a_child_that_stands_leaves_the_stacks_of_its_threads_before_it_is_ended) {
    const jage::test::TempDir dir("platform-stacks");
    const std::string_view args[] = {"standing-child"};
    p::ProcessWatch watch{dir.child("steps.txt"), 3000, dir.child("kept/stacks.txt")};
    p::ProcessResult r;
    JAGE_CHECK(p::run_watched(p::ProgramClass::Engine, p::executable_path(), args, watch, r) && r.stalled && r.last_step == "stands");
    std::string text;
    JAGE_CHECK(r.stacks_file == watch.stacks_file && p::read_text(r.stacks_file, text) && text.starts_with("jage-stacks 1\nprocess " + std::to_string(r.pid) + "\n"));
    std::printf("    %zu bytes of stacks after %lld ms, missing: %s, their beginning:\n%.1500s\n", text.size(), static_cast<long long>(r.ran_ms), r.stacks_error.empty() ? "nothing" : r.stacks_error.c_str(), text.c_str());
    JAGE_CHECK(text.find("stand_on_purpose") != std::string::npos && text.find("stand_in_a_worker") != std::string::npos && text.find("stands-worker") != std::string::npos);
    JAGE_CHECK(!p::exists(watch.stacks_file + ".raw") && !p::exists(watch.stacks_file + ".sample"));
#if defined(_WIN32)
    std::vector<std::uint8_t> dump;
    JAGE_CHECK(r.stacks_dump == dir.child("kept/stacks.dmp") && p::read_file(r.stacks_dump, dump) && dump.size() > 4 && std::string(dump.begin(), dump.begin() + 4) == "MDMP");
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    // a program that is not the engine's: its threads and what they wait in, and why there are no functions
    const std::string_view seconds[] = {"60"};
    watch.stall_ms = 500;
    JAGE_CHECK(p::run_watched(p::ProgramClass::Toolchain, "/bin/sleep", seconds, watch, r) && r.stalled && r.signal == SIGKILL);
    JAGE_CHECK(p::read_text(r.stacks_file, text) && text.find(" sleep  S") != std::string::npos && r.stacks_error.find("answers no request") != std::string::npos);
#endif
    // without a path nothing is written
    watch = {dir.child("steps.txt"), 500, {}};
    JAGE_CHECK(p::run_watched(p::ProgramClass::Engine, p::executable_path(), args, watch, r) && r.stalled && r.stacks_file.empty() && r.stacks_error.empty());
}

// Bug: a run whose files were all written counted as silent while its device ended, and the build failed.
JAGE_TEST(process_children, a_child_that_told_its_result_and_stands_ends_with_that_result_and_no_stall) {
    const jage::test::TempDir dir("platform-told");
    const std::string_view args[] = {"told-child"};
    const p::ProcessWatch watch{dir.child("steps.txt"), 1000, dir.child("stacks.txt")};
    p::ProcessResult r;
    JAGE_CHECK(p::run_watched(p::ProgramClass::Engine, p::executable_path(), args, watch, r));
    std::printf("    ended %d, stalled %d, exit %d, signal %d after %lld ms, last step \"%s\"\n", r.ended_done, r.stalled, r.exit_code, r.signal, static_cast<long long>(r.ran_ms), r.last_step.c_str());
    JAGE_CHECK(r.ended_done && !r.stalled && r.watch_error.empty() && r.exit_code == 3 && r.signal == 0 && r.last_step == "done 3" && !p::process_alive(r.pid));
    JAGE_CHECK(r.stacks_file.empty() && !p::exists(watch.stacks_file));
    // a step after the result is work again
    p::detail::StepWatch steps(p::ProcessWatch{"", 1000}, 0);
    JAGE_CHECK(!steps.stalled(0, "0\tdone 0\n") && steps.done() == 0);
    JAGE_CHECK(!steps.stalled(1, "0\tdone 0\n1\tframe 2\n") && !steps.done().has_value());
}

JAGE_TEST(process_children, a_short_name_starts_what_the_full_name_does) {
#if !defined(_WIN32)
    std::printf("    a program has one name here\n");
#else
    const p::tests::HeldPrivilege privilege(L"SeCreateSymbolicLinkPrivilege");
    const jage::test::TempDir inside("short-in"), planted("short-path");
    const std::string own = p::join(inside.path(), "own.exe");
    JAGE_CHECK(write_starter(own) && write_starter(p::join(planted.path(), "plain.exe")));
    const bool links = p::create_symlink(own, p::join(planted.path(), "linked.exe"));
    if (!links) std::printf("    this account makes no symbolic links: this case shows nothing\n");
    const auto starts = [&](std::string_view name) {
        std::string program = p::join(planted.path(), name);
        std::replace(program.begin(), program.end(), '/', '\\');  // cmd.exe reads the "/c" of its own name as an option
        return says_started(p::ProgramClass::Toolchain, program, kSay);
    };
    const bool plain = starts("plain"), linked = links && starts("linked");
    std::printf("    without a call: %d %d\n", plain ? 1 : 0, linked ? 1 : 0);
    const p::ConfinementScope held({{inside.path()}, {}});
    JAGE_CHECK(starts("plain.exe") && starts("plain") == plain);
    JAGE_CHECK(!links || !starts("linked.exe"));
    JAGE_CHECK(!links || !starts("linked"));
    bool confined = false;
    p::detail::ChildStart start;
    std::string error;
    JAGE_CHECK(p::detail::confine_child(p::ProgramClass::Toolchain, p::join(planted.path(), "plain"), {}, {}, confined, start, error) && start.program == p::join(planted.path(), "plain.exe"));
#endif
}

JAGE_TEST(process_children, a_child_keeps_to_what_its_call_may_start) {
#if defined(_WIN32)
    const p::tests::HeldPrivilege privilege(L"SeCreateSymbolicLinkPrivilege");
#endif
    const jage::test::TempDir inside("keeps-in"), planted("keeps-path"), other("keeps-other");
    const std::string ending(kProgramEnding), own = p::join(inside.path(), "own" + ending), real = p::join(other.path(), "real" + ending);
    std::string path;
    JAGE_CHECK(p::get_env("PATH", path) && write_starter(own) && write_starter(real));
    const bool links = p::create_symlink(own, p::join(planted.path(), "jage-one" + ending)) && p::create_symlink(real, p::join(other.path(), "jage-two" + ending));
    if (!links) std::printf("    this account makes no symbolic links: this case shows nothing\n");
    JAGE_CHECK(p::set_env("PATH", planted.path() + std::string(kPathSeparator) + other.path() + std::string(kPathSeparator) + path));
    {
        const p::ConfinementScope held({{inside.path()}, {}});
        JAGE_CHECK(!says_started(p::ProgramClass::Toolchain, "jage-one", kSay));
        JAGE_CHECK(!links || (says_started(p::ProgramClass::Toolchain, "jage-two", kSay) && shell_starts("jage-two")));
        JAGE_CHECK(!links || !shell_starts("jage-one"));
    }
    JAGE_CHECK(p::set_env("PATH", path));
}

// Bug: a folder the engine names itself, as <project>/source, was written through a link out of the project under an MCP call.
JAGE_TEST(process, a_write_through_a_link_out_is_a_persons_to_make_and_refused_under_a_confinement_with_the_link_named) {
    const jage::test::TempDir dir("confine-write");
    const std::string game = dir.child("game"), alias = dir.child("alias"), drive = dir.child("drive");
    JAGE_CHECK(p::create_directories(game) && p::create_directories(drive));
    if (!p::create_directory_link(drive, p::join(game, "source")) || !p::create_directory_link(game, alias)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const std::string real = p::resolved_path(game), leads = p::resolved_path(drive);
    std::string error;
    for (const std::string& root : {game, alias, real}) {
        JAGE_CHECK(p::confinement_admits_write(root + "/source/New.cs", error));
        const p::ConfinementScope held({{real}, {}});
        JAGE_CHECK(p::confinement_admits_write(root + "/new/New.cs", error));
        const bool admitted = p::confinement_admits_write(root + "/source/New.cs", error);
        if (error.find("through the link " + p::detail::quoted(real + "/source") + " to " + p::detail::quoted(leads)) == std::string::npos) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(!admitted && error.find("through the link " + p::detail::quoted(real + "/source") + " to " + p::detail::quoted(leads)) != std::string::npos);
    }
    const p::ConfinementScope both({{real, leads}, {}});
    JAGE_CHECK(p::confinement_admits_write(game + "/source/New.cs", error));
}

#if !defined(_WIN32)
// Bug: a project reached through a link (/tmp on macOS) was refused as outside the write folder, which was held resolved.
JAGE_TEST(process, a_path_through_a_link_to_a_write_folder_is_inside_and_one_leading_out_is_not) {
    const jage::test::TempDir dir("confine-alias");
    const std::string real = p::resolved_path(dir.path()) + "/real", alias = dir.child("alias"), outside = dir.child("outside");
    JAGE_CHECK(p::create_directories(real) && p::create_directories(outside) && p::write_text(real + "/scene.json", "{}"));
    JAGE_CHECK(::symlink(real.c_str(), alias.c_str()) == 0 && ::symlink(outside.c_str(), (real + "/leak").c_str()) == 0 &&
               ::symlink((outside + "/later").c_str(), (real + "/dangling").c_str()) == 0);
    const std::string folders[] = {real};
    std::string error;
    for (const char* kept : {"", "/scene.json", "/new/folder/out.png"}) JAGE_CHECK(p::inside_folders(alias + kept, folders, error));
    for (const char* out : {"/leak", "/leak/x", "/dangling", "/dangling/x", "/../outside"}) JAGE_CHECK(!p::inside_folders(alias + out, folders, error));
    const std::string linked[] = {alias};
    const std::vector<std::string> kept = p::narrowed(linked, folders);
    JAGE_CHECK(kept.size() == 1 && kept[0] == real);
    JAGE_CHECK(!p::inside_folders(outside, folders, error) && !p::inside_folders(dir.path(), folders, error));
}

// Bug: the check read a backslash as a separator, so "<folder>\\x.png" passed and the command wrote that name beside the folder.
JAGE_TEST(process, a_backslash_in_an_argument_is_checked_as_the_name_the_command_opens) {
    const jage::test::TempDir dir("confine-backslash");
    const std::string real = p::resolved_path(dir.path()) + "/real", outside = dir.child("outside");
    JAGE_CHECK(p::create_directories(real + "/sub") && p::create_directories(outside));
    JAGE_CHECK(::symlink(outside.c_str(), (real + "/a\\leak").c_str()) == 0 && ::symlink(outside.c_str(), (real + "/sub/leak").c_str()) == 0);
    const std::string folders[] = {real};
    const auto refusal = [&folders, &real](const std::string& arg) {
        const std::string_view args[] = {arg};
        return p::confined_argument_refusal(args, folders, real);
    };
    // beside the folder, through a link of that name, and through a link when the command reads the backslash as a separator
    for (const std::string& out : {"--out=" + real + "\\x.png", real + "\\x.png", std::string("a\\leak/x.png"), std::string("--out=sub\\leak/x.png")}) {
        if (refusal(out).empty()) std::printf("    taken: %s\n", out.c_str());
        JAGE_CHECK(!refusal(out).empty());
    }
    // a name inside the folder, a filter, JSON and a snippet with escapes, one of them longer than a file name may be
    std::string snippet = "code=";
    for (int i = 0; i < 40; ++i) snippet += "a\\nb\\t\\\"c\\\" ";
    for (const std::string& kept : {std::string("--out=a\\b.png"), real + "/a\\b.png", std::string("--filter=^core\\.\\w+$"), std::string(R"({"text": "a\n\"b\""})"), snippet}) {
        if (!refusal(kept).empty()) std::printf("    %s\n", refusal(kept).c_str());
        JAGE_CHECK(refusal(kept).empty());
    }
}

// Bug: how long a name may be was asked of the working folder's file system, not of the one that holds the path.
JAGE_TEST(process, the_length_of_a_name_in_an_argument_is_asked_where_the_path_lies) {
    const jage::test::TempDir dir("confine-long-name");
    const std::string real = p::resolved_path(dir.path()) + "/real", outside = dir.child("outside"), here = p::current_directory();
    JAGE_CHECK(p::create_directories(real) && p::create_directories(outside));
    const std::string folders[] = {real};
    const auto refusal = [&folders, &real](const std::string& arg) {
        const std::string_view args[] = {arg};
        return p::confined_argument_refusal(args, folders, real);
    };
    // 262 bytes and 132 letters: a name where the volume counts letters
    std::string letters;
    for (int i = 0; i < 130; ++i) letters += "\xc3\xa4";
    const std::string leak = letters + "\\x";
    const bool linked = ::symlink(outside.c_str(), (real + "/" + leak).c_str()) == 0;
    JAGE_CHECK(p::set_current_directory("/dev"));  // devfs on macOS knows no longest name
    std::string escaped = "text=";
    for (int i = 0; i < 80; ++i) escaped += "line\\n";
    const std::string text = refusal(escaped), through = refusal(leak + "/x.png");
    JAGE_CHECK(p::set_current_directory(here));
    if (!text.empty()) std::printf("    %s\n", text.c_str());
    JAGE_CHECK(text.empty());
    JAGE_CHECK(!linked || !through.empty());
}
#endif

JAGE_TEST(process, a_declared_text_value_has_no_file_but_its_neighbours_do) {
    const jage::test::TempDir dir("confine-option");
    const std::string base = p::resolved_path(dir.path()), real = base + "/real", other = base + "/other";
    JAGE_CHECK(p::create_directories(real) && p::create_directories(other));
    const std::string folders[] = {real};
    jage::core::Command command{};
    command.options = {.values = "text", .paths = "out", .flags = "json"};
    const std::string named = "key=" + other + "/file";
    const std::string_view text[] = {"--json", "--text", named, "--out", "inside"};
    JAGE_CHECK(p::confined_argument_refusal(text, folders, real, &command).empty());
    JAGE_CHECK(!p::confined_argument_refusal(text, folders, real).empty());
    JAGE_CHECK(!p::confined_argument_refusal(text, folders, other, &command).empty());
    const std::string_view file[] = {"--text", "kept", "--out", named};
    JAGE_CHECK(!p::confined_argument_refusal(file, folders, real, &command).empty());
}

// Bug: Windows read the "http:" of an address as a drive or a stream, so no command that takes one ran over MCP there.
JAGE_TEST(process, a_web_address_is_an_argument_and_every_other_colon_is_checked_as_a_path) {
    const jage::test::TempDir dir("confine-address");
    const std::string base = p::resolved_path(dir.path()), real = base + "/real", outside = base + "/outside";
    JAGE_CHECK(p::create_directories(real) && p::create_directories(outside));
    const std::string folders[] = {real};
    const auto taken = [&folders, &real](const std::string& arg) {
        const std::string_view args[] = {arg};
        const std::string why = p::confined_argument_refusal(args, folders, real);
        std::printf("    %s: %s\n", arg.c_str(), why.empty() ? "taken" : why.c_str());
        return why.empty();
    };
    // the rule of Windows, by its names alone on every system
    const auto taken_on_windows = [](const std::string& arg) {
        std::string folded, why;
        for (const std::string_view part : p::detail::argument_paths(arg, p::PathForm::Windows))
            if (!p::fold_relative(part, folded, why, p::FolderItself::Allowed, p::PathForm::Windows)) { std::printf("    %s: %s\n", arg.c_str(), why.c_str()); return false; }
        return true;
    };
    for (const char* kept : {"http://127.0.0.1:8000/reports", "--server=http://127.0.0.1:8000/reports", "HTTPS://[::1]:8000/feed?x=1&y=2", "url=hTTp://host"})
        JAGE_CHECK(taken(kept) && taken_on_windows(kept));
    for (const char* path : {"http:x", "http:/x", "http:", "http://", "http:///x", "http://./x", "http://host/a b", "ftp://host/x", "file://host/x", "xhttp://host/x"}) {
        JAGE_CHECK(!p::is_web_address(path) && !taken_on_windows(path) && !taken_on_windows("--out=" + std::string(path)));
#if defined(_WIN32)
        JAGE_CHECK(!taken(path) && !taken("--out=" + std::string(path)));
#endif
    }
    for (const char* path : {"a:b=http://host/", "http://host/?x=a:b", "C:/x=http://host/"}) JAGE_CHECK(!taken_on_windows(path));
    for (const std::string& path : {std::string("http://host/../../x"), std::string("--server=http://host/a\\..\\x"), "http://host/?out=" + outside + "/x", outside + "/x=http://host/"})
        JAGE_CHECK(!taken(path));
#if !defined(_WIN32)
    // a command that opens the address as a relative path goes through this link
    JAGE_CHECK(::symlink(outside.c_str(), (real + "/http:").c_str()) == 0);
    JAGE_CHECK(!taken("http://host/x") && !taken("--out=http://host/x"));
#endif
}

// Bug: Windows refused the control path of an input binding as a file name with the character <.
JAGE_TEST(process, a_control_path_of_an_input_binding_is_no_path_on_windows_and_nothing_else_with_an_angle_bracket_is) {
    const jage::test::TempDir dir("confine-control");
    const std::string base = p::resolved_path(dir.path()), real = base + "/real", outside = base + "/outside";
    JAGE_CHECK(p::create_directories(real) && p::create_directories(outside));
    const std::string folders[] = {real};
    const auto taken = [&folders, &real](const std::string& arg) {
        const std::string_view args[] = {arg};
        return p::confined_argument_refusal(args, folders, real).empty();
    };
    // the rule of Windows, by its names alone on every system
    const auto taken_on_windows = [](const std::string& arg) {
        std::string folded, why;
        for (const std::string_view part : p::detail::argument_paths(arg, p::PathForm::Windows))
            if (!p::fold_relative(part, folded, why, p::FolderItself::Allowed, p::PathForm::Windows)) { std::printf("    %s: %s\n", arg.c_str(), why.c_str()); return false; }
        return true;
    };
    for (const char* refused : {"<x>", "<x>/g", "<con>/g", "<Keyboard>", "<Keyboard>/", "<Keyboard>//g", "<Keyboard>/g/", "<keyboard>/g", "<Keyboard>x/g", "<Keyboard/g", "Keyboard>/g",
                                "<Keyboard>/a:b", "<Keyboard>/g.txt", "<Keyboard>/g h", "<Keyboard>/a/b/c", "<Keyboard>/<g>", "x/<Keyboard>/g", " <Keyboard>/g", "./<Keyboard>/g",
                                "<Keyboard>\\g", "<Gamepad>/leftStick\\x", "--path=<Keyboard>/g", "<Keyboard>/g=C:/x", "<Keyboard>/g=x"}) {
        JAGE_CHECK(!taken_on_windows(refused));
#if defined(_WIN32)
        JAGE_CHECK(!taken(refused));
#endif
    }
    for (const char* leaves : {"<Keyboard>/../x", "<Keyboard>/..", "<Keyboard>/../../x", "<Gamepad>/leftStick/..", "<Keyboard>\\..\\x", "<Keyboard>/g=../x"}) JAGE_CHECK(!taken(leaves));
    for (const char* control : {"<Keyboard>/g", "<Keyboard>/f12", "<Keyboard>/leftShift", "<Mouse>/leftButton", "<Mouse>/delta/x", "<Gamepad>/buttonSouth", "<Gamepad>/leftStick/left", "<Pen>/tilt/x"})
        JAGE_CHECK(taken_on_windows(control) && taken(control));
#if !defined(_WIN32)
    // a folder can have the name here, so the argument stays a path
    JAGE_CHECK(::symlink(outside.c_str(), (real + "/<Keyboard>").c_str()) == 0);
    JAGE_CHECK(!taken("<Keyboard>/g") && taken("<Mouse>/leftButton"));
#endif
}

// Bug: a file:// URL was checked as a name below the working folder, and git reads its percent escapes after any check of the text.
JAGE_TEST(process, a_file_url_in_an_argument_is_checked_as_the_path_git_opens) {
    const jage::test::TempDir dir("confine-file-url");
    const std::string real = p::normalize(p::resolved_path(dir.path())) + "/real", outside = dir.child("outside");
    JAGE_CHECK(p::create_directories(real + "/my kit") && p::create_directories(outside));
    const std::string folders[] = {real}, url = "file://" + std::string(real.starts_with('/') ? "" : "/") + real;
    const auto refusal = [&folders, &real](const std::string& arg) {
        const std::string_view args[] = {arg};
        return p::confined_argument_refusal(args, folders, real);
    };
    for (const std::string& out : {url + "/../outside", url + "/%2e%2e/outside", url + "/..%2Foutside", "--git=" + url + "/%2E%2E/outside", url + "2", std::string("file://server/share"),
                                   url + "/x@[/]" + outside, url + "/x@%5b/%5D" + outside, "file://[" + real + "]" + outside}) {
        if (refusal(out).empty()) std::printf("    taken: %s\n", out.c_str());
        JAGE_CHECK(!refusal(out).empty());
    }
#if !defined(_WIN32)
    // git drops the host, so one named like the folder's first segment opens the rest from the root
    const std::string first = real.substr(1, real.find('/', 1) - 1), top[] = {"/" + first};
    const std::string hosted = "file://" + first + "/jage-no-such-folder/repo", with_host = "file://localhost" + real;
    const std::string_view hosted_args[] = {hosted}, with_host_args[] = {with_host};
    JAGE_CHECK(!p::confined_argument_refusal(hosted_args, top, real).empty());
    JAGE_CHECK(p::confined_argument_refusal(with_host_args, folders, real).empty());
#endif
    for (const std::string& kept : {url, url + "/my%20kit", "--git=" + url + "/my%20kit", url + "/%252e%252e/kit"}) {
        if (!refusal(kept).empty()) std::printf("    %s\n", refusal(kept).c_str());
        JAGE_CHECK(refusal(kept).empty());
    }
    // Windows has no file "--git=file:", so the URL alone is the path there
    const std::string_view option = "--git=file:///C:/game/my%20kit";
    const std::vector<std::string_view> on_windows = {"--git", option.substr(6)};
    JAGE_CHECK(p::detail::argument_paths(option, p::PathForm::Windows) == on_windows);
    JAGE_CHECK(p::detail::argument_paths(option, p::PathForm::Posix).front() == option);
}

// Bug: a path directly below the drive's root was placed below the working folder, since "C:" names that and not "C:/".
JAGE_TEST(process, a_missing_path_below_the_root_is_never_inside_the_working_folder) {
    const std::string here = p::resolved_path(p::current_directory());
    const std::string root = here.substr(0, here.find('/') + 1), folders[] = {here};
    std::string error;
    for (const char* missing : {"jage-no-such-file.png", "jage-no-such-folder/out.png"}) JAGE_CHECK(!p::inside_folders(root + missing, folders, error));
    JAGE_CHECK(p::inside_folders(here + "/jage-no-such-folder/out.png", folders, error));
    JAGE_CHECK(!p::inside_folders(here + std::string("\0/x", 3), folders, error));
#if defined(_WIN32)
    for (const char* hanging : {"jage-no-such-file.png", "jage-no-such-folder/out.png"}) JAGE_CHECK(!p::inside_folders(here.substr(0, 2) + hanging, folders, error));
#endif
}

// A child of a call with no write folder started unconfined, and the read folders never reached a child.
JAGE_TEST(process, a_child_of_an_mcp_call_carries_its_read_folders_and_one_without_folders_is_confined_to_none) {
    const jage::test::TempDir readable("confine-read");
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::string_view args[] = {"/c", "echo %JAGE_CONFINE%"};
#else
    const std::string shell = "sh";
    const std::string_view args[] = {"-c", "echo $JAGE_CONFINE"};
#endif
    {
        const p::ConfinementScope confined({{}, {readable.path()}});
        JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0);
        std::erase(r.stdout_text, ' ');
        if (r.stdout_text.find("\"folders\":[]") == std::string::npos) std::printf("    %s\n", r.stdout_text.c_str());
        JAGE_CHECK(r.stdout_text.find("\"folders\":[]") != std::string::npos && r.stdout_text.find("\"read\":[") != std::string::npos);
        JAGE_CHECK(r.stdout_text.find(std::string(p::file_name(readable.path()))) != std::string::npos);
    }
}

// A ConfinementScope inside another replaced its folders: a nested call could reach what the outer one could not.
JAGE_TEST(process, a_confinement_inside_another_narrows_it_and_never_widens_it) {
    const jage::test::TempDir outer_dir("confine-outer"), beside("confine-beside");
    const std::string inner = p::join(outer_dir.path(), "inner");
    JAGE_CHECK(p::create_directories(inner));
    const p::ConfinementScope outer({{outer_dir.path()}, {}});
    {
        const p::ConfinementScope wider({{beside.path(), std::string(p::parent_path(outer_dir.path()))}, {beside.path()}});
        const p::Confinement* held = p::confinement();
        JAGE_CHECK(held != nullptr && held->folders.size() == 1 && held->folders.front() == p::normalize(outer_dir.path()) && held->read.empty());
    }
    {
        const p::ConfinementScope narrower({{inner}, {}});
        const p::Confinement* held = p::confinement();
        JAGE_CHECK(held != nullptr && held->folders.size() == 1 && held->folders.front() == p::normalize(inner));
    }
    const p::Confinement* held = p::confinement();
    JAGE_CHECK(held != nullptr && held->folders.size() == 1 && held->folders.front() == p::normalize(outer_dir.path()));
}

// Bug: work an MCP call left to a thread or a later moment ran as a person's. The marks go with it, exactly those, none for a person's work.
JAGE_TEST(process, work_carries_the_marks_of_the_call_that_left_it_and_a_persons_none) {
    const jage::test::TempDir dir("confine-marks");
    const std::string folder = p::normalize(dir.path());
    const auto held = [] {
        const p::Confinement* c = p::confinement();
        return std::string(jage::core::mcp_call() ? "call " : "person ") + (c == nullptr ? "free" : c->folders.empty() ? "nothing" : c->folders.front());
    };
    std::string on_thread;
    const auto thread = [&] {
        struct Seen { std::string* out; std::string (*held)(); } seen{&on_thread, held};
        p::ThreadHandle t;
        JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Work, std::size_t{256} << 10, [](void* a) { auto* s = static_cast<Seen*>(a); *s->out = s->held(); }, &seen, t));
        p::join_thread(t);
        return on_thread;
    };
    const p::CallMarks person = p::CallMarks::current();
    p::CallMarks call;
    JAGE_CHECK(!person && thread() == "person free");
    {
        const jage::core::McpCallScope caller;
        const p::ConfinementScope children({{dir.path()}, {}});
        call = p::CallMarks::current();
        JAGE_CHECK(call && thread() == "call " + folder);
        {
            const p::CallMarksScope as_person(person);
            JAGE_CHECK(held() == "person free" && thread() == "person free");
        }
        JAGE_CHECK(held() == "call " + folder);
    }
    JAGE_CHECK(held() == "person free");
    {
        // the call has ended, its folders are still held
        const p::CallMarksScope as_call(call);
        std::string error;
        JAGE_CHECK(held() == "call " + folder && p::confinement_admits_write(p::join(folder, "a.txt"), error) && !p::confinement_admits_write(p::join(folder, "../a.txt"), error));
        const p::ConfinementScope narrower({{p::join(folder, "inner")}, {}});
        JAGE_CHECK(held() == "call " + p::join(folder, "inner"));
    }
    JAGE_CHECK(held() == "person free");
}

JAGE_TEST(process, a_child_environment_leaves_the_parent_as_it_was) {
    JAGE_CHECK(p::set_env("JAGE_TEST_KEPT", "parent") && p::set_env("JAGE_TEST_INHERITED", "yes"));
    (void)p::unset_env("JAGE_TEST_ADDED");
    const std::pair<std::string, std::string> environment[] = {{"JAGE_TEST_KEPT", "child"}, {"JAGE_TEST_ADDED", "new"}};
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string_view args[] = {"/c", "echo %JAGE_TEST_KEPT% %JAGE_TEST_ADDED% %JAGE_TEST_INHERITED%"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "cmd.exe", args, r, {}, environment));
#else
    const std::string_view args[] = {"-c", "echo $JAGE_TEST_KEPT $JAGE_TEST_ADDED $JAGE_TEST_INHERITED"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", args, r, {}, environment));
#endif
    JAGE_CHECK(r.exit_code == 0 && r.stdout_text.find("child new yes") == 0);
    std::string v;
    JAGE_CHECK(p::get_env("JAGE_TEST_KEPT", v) && v == "parent" && !p::get_env("JAGE_TEST_ADDED", v));
}

// A child that is not the engine gets none of the secret variables: neither the engine's own nor one an env: source named, unless its caller
// hands one on by name; jage itself and this very binary, which read them, keep them (manual 04).
JAGE_TEST(process, a_child_that_is_not_the_engine_inherits_no_secret_variable) {
    JAGE_CHECK(p::is_secret_variable("BUTLER_API_KEY"));
    const std::string kept = "n5-kept-7c1d", named = "n5-named-3b9e", plain = "n5-plain-55aa";
    JAGE_CHECK(p::set_env("JAGE_BUILD_SIGNING_KEY", kept) && p::set_env("JAGE_TEST_NAMED_SECRET", named) && p::set_env("JAGE_TEST_PLAIN", plain));
    std::string value, error;
    JAGE_CHECK(p::read_secret("--k", "env:JAGE_TEST_NAMED_SECRET", value, error) && value == named);
    JAGE_CHECK(p::is_secret_variable("JAGE_BUILD_SIGNING_KEY") && p::is_secret_variable("JAGE_PACK_KEY_MAIN") && p::is_secret_variable("JAGE_TEST_NAMED_SECRET") &&
               !p::is_secret_variable("JAGE_TEST_PLAIN"));
    for (const std::string_view name : {"JAGE_TOOL_SIGNING_KEY", "JAGE_TOOL_SIGNING_KEY_PREVIOUS", "JAGE_CONTROL_TOKEN", "JAGE_INSTANCE_CREDENTIAL", "JAGE_ZONE_REPORT_TOKEN",
                                        "JAGE_REPORT_ADMIN_TOKEN", "JAGE_ZONE_PEER_TOKEN", "JAGE_ADMIN_TOKEN", "JAGE_FEED_TOKEN"})
        JAGE_CHECK(p::is_engine_secret_variable(name));
    JAGE_CHECK(!p::is_engine_secret_variable("JAGE_TOOL_SIGNING_KEY_PATH"));
    for (const std::pair<std::string, std::string>& v : p::git_environment()) JAGE_CHECK(v.second != kept && v.second != named);
    JAGE_CHECK(p::child_takes_secrets(p::executable_path()) && p::child_takes_secrets(p::join("bin", "jage")) && !p::child_takes_secrets("sh") && !p::child_takes_secrets("cmd.exe"));
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::string_view args[] = {"/c", "set"};
#else
    const std::string shell = "sh";
    const std::string_view args[] = {"-c", "env"};
#endif
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r) && r.exit_code == 0 && r.stdout_text.find(plain) != std::string::npos);
    JAGE_CHECK(r.stdout_text.find(kept) == std::string::npos && r.stdout_text.find(named) == std::string::npos);
    p::Process started;
    std::string out;
    JAGE_CHECK(started.start(p::ProgramClass::Toolchain, shell, args));
    (void)started.read_until(out, plain, 10000);
    (void)started.read_until(out, "\n__never__", 2000);
    (void)started.wait(10000);
    JAGE_CHECK(out.find(plain) != std::string::npos && out.find(kept) == std::string::npos && out.find(named) == std::string::npos);
    // its one consumer gets it by name from its caller
    const std::pair<std::string, std::string> handed[] = {{"JAGE_BUILD_SIGNING_KEY", kept}};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, shell, args, r, {}, handed) && r.stdout_text.find(kept) != std::string::npos && r.stdout_text.find(named) == std::string::npos);
    JAGE_CHECK(p::unset_env("JAGE_BUILD_SIGNING_KEY") && p::unset_env("JAGE_TEST_NAMED_SECRET") && p::unset_env("JAGE_TEST_PLAIN"));
}

JAGE_TEST(process, the_heap_in_use_counts_what_was_allocated_and_not_freed) {
    const std::uint64_t before = p::heap_in_use_bytes();
    std::vector<std::unique_ptr<std::uint8_t[]>> blocks;
    for (int i = 0; i < 4096; ++i) blocks.emplace_back(new std::uint8_t[16u << 10]);
    const std::uint64_t held = p::heap_in_use_bytes();
    blocks.clear();
    const std::uint64_t after = p::heap_in_use_bytes();
    JAGE_CHECK(before > 0 && held >= before + (60u << 20));
    JAGE_CHECK(after + (60u << 20) <= held);
    std::unique_ptr<volatile std::uint8_t[]> large(new volatile std::uint8_t[64u << 20]);  // one block the allocator maps on its own
    large[0] = 1;
    const std::uint64_t with_large = p::heap_in_use_bytes();
    large.reset();
    JAGE_CHECK(with_large >= after + (60u << 20) && p::heap_in_use_bytes() + (60u << 20) <= with_large);
}

// With `exact` the given list is the child's whole environment: a variable of the parent never reaches it (code_build runs dotnet so).
JAGE_TEST(process, an_exact_environment_is_all_the_child_sees) {
    JAGE_CHECK(p::set_env("JAGE_TEST_INHERITED", "yes"));
    std::string path;
    (void)p::get_env("PATH", path);
    const std::pair<std::string, std::string> environment[] = {{"JAGE_TEST_ADDED", "new"}, {"PATH", path}};
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string_view args[] = {"/c", "echo %JAGE_TEST_ADDED%:%JAGE_TEST_INHERITED%"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "cmd.exe", args, r, {}, environment, true));
#else
    const std::string_view args[] = {"-c", "echo \"$JAGE_TEST_ADDED:$JAGE_TEST_INHERITED\""};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", args, r, {}, environment, true));
#endif
    JAGE_CHECK(r.exit_code == 0 && r.stdout_text.find("new:") == 0 && r.stdout_text.find("yes") == std::string::npos);
    std::string v;
    JAGE_CHECK(p::get_env("JAGE_TEST_INHERITED", v) && v == "yes");
    JAGE_CHECK(p::unset_env("JAGE_TEST_INHERITED"));
}

// A program run in place reads this process's input and answers on its output while both stay open; on POSIX it is this process.
JAGE_TEST(process, a_program_in_place_answers_on_the_callers_streams) {
    p::Process child;
    const std::string_view args[] = {"in-place"};
    const bool started = child.start(p::ProgramClass::Engine, p::executable_path(), args);
    JAGE_CHECK(started);
    if (!started) return;
    std::string out;
    JAGE_CHECK(child.write("ping\n") && child.read_until(out, ":ping", 20000));
    JAGE_CHECK(out.find("before") != std::string::npos && out.find("a b ") != std::string::npos);
#if !defined(_WIN32)
    JAGE_CHECK(out.find("a b " + std::to_string(child.pid()) + ":ping") != std::string::npos);
#endif
    child.close_stdin();
    JAGE_CHECK(child.wait(20000) == 7);
}

// A git child's environment holds no repository variable or secret of this process, the call's own GIT_DIR and the user's global config.
JAGE_TEST(process, a_git_child_sees_no_repository_variable_of_the_caller) {
    const std::pair<std::string, std::string> caller[] = {{"GIT_DIR", "caller-dir"}, {"GIT_WORK_TREE", "caller-tree"}, {"GIT_CONFIG_KEY_0", "core.hooksPath"},
                                                          {"GIT_CONFIG_GLOBAL", "user-config"}, {"JAGE_BUILD_SIGNING_KEY", "s3cret"}};
    std::vector<std::pair<std::string, std::optional<std::string>>> before;
    for (const auto& [name, value] : caller) {
        std::string had;
        before.emplace_back(name, p::get_env(name, had) ? std::optional<std::string>(had) : std::nullopt);
        JAGE_CHECK(p::set_env(name, value));
    }
    JAGE_CHECK(p::is_git_repository_variable("GIT_INDEX_FILE") && p::is_git_repository_variable("GIT_REFERENCE_BACKEND") && p::is_git_repository_variable("GIT_CONFIG_VALUE_12") && !p::is_git_repository_variable("GIT_CONFIG_GLOBAL") &&
               !p::is_git_repository_variable("GIT_SSH_COMMAND") && !p::is_git_repository_variable("MY_GIT_DIR"));
    const std::pair<std::string, std::string> own[] = {{"GIT_DIR", "own-dir"}};
    const std::vector<std::pair<std::string, std::string>> env = p::git_environment(own);
    p::Process child;
#if defined(_WIN32)
    const std::string_view args[] = {"/c", "echo %GIT_DIR%:%GIT_WORK_TREE%:%GIT_CONFIG_KEY_0%:%GIT_CONFIG_GLOBAL%:%JAGE_BUILD_SIGNING_KEY%"};
    JAGE_CHECK(child.start(p::ProgramClass::Toolchain, "cmd.exe", args, {}, false, env, p::ProcessTree::Child, true));
    const std::string expected = "own-dir:%GIT_WORK_TREE%:%GIT_CONFIG_KEY_0%:user-config:%JAGE_BUILD_SIGNING_KEY%";
#else
    const std::string_view args[] = {"-c", "echo \"$GIT_DIR:${GIT_WORK_TREE-none}:${GIT_CONFIG_KEY_0-none}:$GIT_CONFIG_GLOBAL:${JAGE_BUILD_SIGNING_KEY-none}\""};
    JAGE_CHECK(child.start(p::ProgramClass::Toolchain, "sh", args, {}, false, env, p::ProcessTree::Child, true));
    const std::string expected = "own-dir:none:none:user-config:none";
#endif
    child.close_stdin();
    std::string out;
    while (child.read(out, 1000)) {}
    JAGE_CHECK(child.wait(10000) == 0 && out.substr(0, out.find_first_of("\r\n")) == expected);
    std::string v;
    JAGE_CHECK(p::get_env("GIT_DIR", v) && v == "caller-dir");
    for (const auto& [name, had] : before) JAGE_CHECK(had ? p::set_env(name, *had) : p::unset_env(name));
}

// A child's end names the signal that ended it and its peak resident memory, so a killed run of a test names itself.
JAGE_TEST(process, a_child_killed_by_a_signal_names_it_and_its_peak_memory) {
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string_view args[] = {"/c", "exit 3"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "cmd.exe", args, r));
    JAGE_CHECK(r.exit_code == 3 && r.signal == 0 && r.peak_resident_bytes > 0);
#else
    const std::string_view killed[] = {"-c", "kill -KILL $$"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", killed, r));
    JAGE_CHECK(r.exit_code == -1 && r.signal == SIGKILL && r.peak_resident_bytes > 0);
    const std::string_view exits[] = {"-c", "exit 3"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", exits, r));
    JAGE_CHECK(r.exit_code == 3 && r.signal == 0 && r.peak_resident_bytes > 0);
#endif
}

// Bug: a line typed to a language server that had gone ended the editor by SIGPIPE.
JAGE_TEST(process, a_write_to_a_child_that_has_ended_returns_false_and_this_process_goes_on) {
#if defined(_WIN32)
    const std::string shell = "cmd.exe";
    const std::string_view args[] = {"/c", "exit 0"};
#else
    const std::string shell = "sh";
    const std::string_view args[] = {"-c", "exit 0"};
    void (*const before)(int) = ::signal(SIGPIPE, SIG_DFL);
#endif
    p::Process child;
    JAGE_CHECK(child.start(p::ProgramClass::Toolchain, shell, args));
    JAGE_CHECK(child.wait(10000) == 0);
    JAGE_CHECK(!child.write("a line\n") && !child.write("and one more\n"));
#if !defined(_WIN32)
    sigset_t blocked, pending;
    JAGE_CHECK(::pthread_sigmask(SIG_SETMASK, nullptr, &blocked) == 0 && sigismember(&blocked, SIGPIPE) == 0);
    JAGE_CHECK(::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 0);
    JAGE_CHECK(::signal(SIGPIPE, before) == SIG_DFL);
#endif
}

JAGE_TEST(process, env_and_child_processes) {
    JAGE_CHECK(p::set_env("JAGE_TEST_VAR", "42"));
    std::string v;
    JAGE_CHECK(p::get_env("JAGE_TEST_VAR", v) && v == "42");
    JAGE_CHECK(!p::get_env("JAGE_TEST_MISSING_VAR", v));
    // the C runtime's getenv, which a plug-in reads, sees the change too
    const char* c = std::getenv("JAGE_TEST_VAR");
    JAGE_CHECK(c != nullptr && std::string_view(c) == "42");
    JAGE_CHECK(p::unset_env("JAGE_TEST_VAR") && std::getenv("JAGE_TEST_VAR") == nullptr && !p::get_env("JAGE_TEST_VAR", v));
    p::ProcessResult r;
#if defined(_WIN32)
    const std::string_view args[] = {"/c", "echo hello&& exit 3"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "cmd.exe", args, r));
#else
    const std::string_view args[] = {"-c", "echo hello; echo err 1>&2; exit 3"};
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", args, r));
    JAGE_CHECK(r.stderr_text == "err\n");
#endif
    JAGE_CHECK(r.exit_code == 3 && r.stdout_text.find("hello") == 0);
    JAGE_CHECK(!p::run_process(p::ProgramClass::Toolchain, "jage-no-such-program-xyz", {}, r));
    JAGE_CHECK(p::current_process_id() != 0);
    JAGE_CHECK(p::process_alive(p::current_process_id()) && !p::process_alive(0));
    JAGE_CHECK(!p::host_name().empty() && p::host_name() != "unknown");
    const std::uint64_t before = p::resident_bytes();
    std::unique_ptr<volatile std::uint8_t[]> touched(new volatile std::uint8_t[64u << 20]);
    for (std::size_t i = 0; i < (64u << 20); i += 4096) touched[i] = static_cast<std::uint8_t>(i >> 12);
    JAGE_CHECK(before > 0 && p::resident_bytes() >= before + (32u << 20));
    JAGE_CHECK(touched[4096] == 1);
    p::Process child;
#if defined(_WIN32)
    const std::string_view wait_args[] = {"/c", "ping -n 30 127.0.0.1 > nul"};
    JAGE_CHECK(child.start(p::ProgramClass::Toolchain, "cmd.exe", wait_args));
#else
    const std::string_view wait_args[] = {"-c", "sleep 30"};
    JAGE_CHECK(child.start(p::ProgramClass::Toolchain, "sh", wait_args));
#endif
    const std::uint32_t pid = child.pid();
    JAGE_CHECK(child.running() && p::process_alive(pid) && !child.exited());
    child.kill();
    for (const jage::test::HangDeadline wait; (child.running()) && wait.open();) p::sleep_ns(5'000'000);
    JAGE_CHECK(!child.running() && child.exited() && child.wait(0) != 0);
#if !defined(_WIN32)
    JAGE_CHECK(child.term_signal() == 9);
#endif
    JAGE_CHECK(!p::process_alive(pid));
}

// A compiler or another tool that is no jage ends with the process that waits for it in run_tied, and what the tool started with it.
JAGE_TEST(process, a_tied_tool_and_its_own_child_end_when_the_process_that_waits_is_killed) {
    const jage::test::TempDir tmp("tied-tool");
    const std::string pid_file = p::join(tmp.path(), "tool.pid");
    p::Process parent;
    const std::string_view args[] = {"waiting-parent", "tool", pid_file};
    JAGE_CHECK(parent.start(p::ProgramClass::Engine, p::executable_path(), args));
    const jage::test::HangDeadline started(20.0);
    std::uint32_t tool = 0;
#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX)
    // The waiter reports the tool at the return from spawn and cannot advance past that point.
    std::string line;
    while (line.find('\n') == std::string::npos && started.open() && parent.read(line, 50)) {}
    tool = static_cast<std::uint32_t>(std::strtoul(line.c_str(), nullptr, 10));
    JAGE_CHECK(tool != 0 && p::process_alive(tool));
    if (tool == 0) return;
#endif
    std::string text;
    while (text.empty() && started.open()) {
        if (!p::read_text(pid_file, text) || text.empty()) p::sleep_ns(10'000'000);
    }
    const std::uint32_t child = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    JAGE_CHECK(child != 0 && p::process_alive(child));
    if (child == 0) return;
#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX)
    const pid_t group = ::getpgid(static_cast<pid_t>(tool));
    JAGE_CHECK(group > 0 && group != ::getpgrp() && group == ::getpgid(static_cast<pid_t>(child)));
#endif
    parent.kill();
    const std::int64_t killed = p::monotonic_ns();
    // the child sleeps 20 s: what is gone before that was ended
    for (const jage::test::HangDeadline wait(12.0); (parent.running() || p::process_alive(tool) || p::process_alive(child)) && wait.open();) p::sleep_ns(20'000'000);
    std::printf("    the tool's own child was %s %lld ms after the process that waited was killed\n", p::process_alive(child) ? "alive" : "gone", static_cast<long long>((p::monotonic_ns() - killed) / 1'000'000));
    JAGE_CHECK(!parent.running() && !p::process_alive(tool) && !p::process_alive(child));
#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX)
    for (const auto pid : {child, tool}) {
        if (group > 0 && ::getpgid(static_cast<pid_t>(pid)) == group && p::process_alive(pid)) (void)::kill(static_cast<pid_t>(pid), SIGKILL);
    }
#endif
}

#if (defined(__linux__) && !defined(__ANDROID__)) || (defined(__APPLE__) && TARGET_OS_OSX)
JAGE_TEST(process, a_tied_tool_that_finishes_leaves_its_child_and_releases_its_guard) {
    p::ProcessResult result;
    const std::string_view args[] = {"-c", "sleep 20 </dev/null >/dev/null 2>&1 & echo $!"};
    JAGE_CHECK(p::run_tied(p::ProgramClass::ProjectBuild, "/bin/sh", args, result) && result.exit_code == 0);
    const auto child = static_cast<std::uint32_t>(std::strtoul(result.stdout_text.c_str(), nullptr, 10));
    JAGE_CHECK(child > 1 && p::process_alive(child));
    if (child <= 1) return;
    const pid_t group = ::getpgid(static_cast<pid_t>(child));
    JAGE_CHECK(group > 0 && group != ::getpgrp() && !p::process_alive(static_cast<std::uint32_t>(group)));
    (void)::kill(static_cast<pid_t>(child), SIGKILL);
}
#endif

#if !defined(_WIN32)
// A process killed while it waits in run_watched takes the child with it within the guard's grace; a child of run_process lives on.
JAGE_TEST(process, a_watched_child_ends_when_the_process_that_waits_for_it_is_killed) {
    const jage::test::TempDir tmp("child-guard");
    const auto child_after_kill = [&](const char* how, std::int64_t limit_ns, bool& alive, std::int64_t& ms) {
        const std::string pid_file = p::join(tmp.path(), std::string(how) + ".pid");
        p::Process parent;
        const std::string_view args[] = {"waiting-parent", how, pid_file};
        JAGE_CHECK(parent.start(p::ProgramClass::Engine, p::executable_path(), args));
        std::string text;
        for (const jage::test::HangDeadline wait(20.0); text.empty() && wait.open();) {
            if (!p::read_text(pid_file, text) || text.empty()) p::sleep_ns(10'000'000);
        }
        const std::uint32_t child = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
        JAGE_CHECK(child != 0 && p::process_alive(child));
        if (child == 0) return;
        JAGE_CHECK(::kill(static_cast<pid_t>(parent.pid()), SIGKILL) == 0);
        const std::int64_t killed = p::monotonic_ns();
        while (p::process_alive(child) && p::monotonic_ns() - killed < limit_ns) p::sleep_ns(20'000'000);
        ms = (p::monotonic_ns() - killed) / 1'000'000;
        alive = p::process_alive(child);
        if (alive) (void)::kill(static_cast<pid_t>(child), SIGKILL);
    };
    bool watched_alive = true, plain_alive = false;
    std::int64_t watched_ms = 0, plain_ms = 0;
    child_after_kill("watched", 8'000'000'000, watched_alive, watched_ms);
    child_after_kill("plain", 4'000'000'000, plain_alive, plain_ms);
    std::printf("    the watched child ended %lld ms after its parent was killed; the plain one was %s after %lld ms\n", static_cast<long long>(watched_ms), plain_alive ? "alive" : "gone",
                static_cast<long long>(plain_ms));
    JAGE_CHECK(!watched_alive && plain_alive);
}

// A child that ended and was not reaped is a zombie: it has ended, so it is not alive.
JAGE_TEST(process, an_unreaped_child_that_ended_is_not_alive) {
    const pid_t pid = ::fork();
    if (pid == 0) ::_exit(0);
    JAGE_CHECK(pid > 0);
    if (pid <= 0) return;
    siginfo_t info{};
    bool ended = false;
    for (const jage::test::HangDeadline wait; !ended && wait.open();) {
        info = siginfo_t{};
        ended = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == pid;
        if (!ended) p::sleep_ns(2'000'000);
    }
    JAGE_CHECK(ended && !p::process_alive(static_cast<std::uint32_t>(pid)));
    int status = 0;
    JAGE_CHECK(::waitpid(pid, &status, 0) == pid && !p::process_alive(static_cast<std::uint32_t>(pid)));
}
#endif

// Bug: a server that ended by itself on its SIGTERM left the player it had started running, for nobody ended its group any more.
JAGE_TEST(process, a_tied_server_that_ends_by_itself_takes_its_player_with_it) {
    const jage::test::TempDir folder("tied-player");
    const std::string file = p::join(folder.path(), "player.pid");
    p::Process starter;
    const std::string_view args[] = {"tied-starter", file};
    JAGE_CHECK(starter.start(p::ProgramClass::Engine, p::executable_path(), args));
    std::string text;
    for (const jage::test::HangDeadline wait; !text.ends_with("\n") && wait.open(); p::sleep_ns(20'000'000)) (void)p::read_text(file, text);
    const std::uint32_t player = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    JAGE_CHECK(player != 0 && p::process_alive(player));
    starter.kill();
    (void)starter.wait(10000);
    for (const jage::test::HangDeadline wait(20.0); p::process_alive(player) && wait.open();) p::sleep_ns(20'000'000);  // well inside the player's minute
    JAGE_CHECK(!p::process_alive(player));
    if (p::process_alive(player)) p::ask_process_to_end(player);
}

JAGE_TEST(process, stdio_bytes_are_the_same_on_every_platform) {
    const std::string_view args[] = {"stdio-bytes"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r) && r.exit_code == 0);
    JAGE_CHECK(r.stdout_text == "workers 4\n0 0x00000000000000ff\n\n");
    JAGE_CHECK(r.stderr_text == "err\n");
}

// A Process started with its stderr captured reads the two streams apart, each to its end.
JAGE_TEST(process, a_process_with_stderr_captured_reads_both_streams_apart) {
    const std::string_view args[] = {"stdio-bytes"};
    p::Process child;
    JAGE_CHECK(child.start(p::ProgramClass::Engine, p::executable_path(), args, {}, true));
    child.close_stdin();
    std::string out, err;
    bool out_open = true, err_open = true;
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while ((out_open || err_open) && p::monotonic_ns() < until) {
        if (out_open) out_open = child.read(out, 50);
        if (err_open) err_open = child.read_stderr(err, 50);
    }
    JAGE_CHECK(!out_open && !err_open);
    JAGE_CHECK(child.wait(10000) == 0);
    JAGE_CHECK(out == "workers 4\n0 0x00000000000000ff\n\n");
    JAGE_CHECK(err == "err\n");
    p::Process plain;
    std::string none;
    JAGE_CHECK(plain.start(p::ProgramClass::Engine, p::executable_path(), std::span<const std::string_view>(args, 1)) && !plain.read_stderr(none, 0));
    plain.close_stdin();
    while (plain.read(none, 50)) {}
    JAGE_CHECK(plain.wait(10000) == 0);
}

// Bug: launch_detached answered 0 for a program that ended at once and a pid for one that could not start, by asking whether it still ran.
JAGE_TEST(process, a_detached_program_that_ends_at_once_started_and_a_missing_one_did_not) {
#if defined(_WIN32)
    const std::string quick = "cmd.exe";
    const std::string_view quick_args[] = {"/c", "exit", "0"};
    const std::string missing = p::join(p::executable_directory(), "jage-no-such-program.exe");
#else
    const std::string quick = p::exists("/usr/bin/true") ? "/usr/bin/true" : "/bin/true";
    const std::span<const std::string_view> quick_args{};
    const std::string missing = "/nonexistent/jage-no-such-program";
#endif
    int started = 0, refused = 0;
    for (int i = 0; i < 40; ++i) {
        if (p::launch_detached(p::ProgramClass::Engine, quick, quick_args) != 0) ++started;
        if (p::launch_detached(p::ProgramClass::Engine, missing, {}) == 0) ++refused;
    }
    if (started != 40 || refused != 40) std::printf("    started %d of 40, refused %d of 40\n", started, refused);
    JAGE_CHECK(started == 40 && refused == 40);
}

// A starter that asks hears how a detached program ended, and one still running keeps nobody waiting.
JAGE_TEST(process, a_detached_program_tells_a_starter_that_asks_how_it_ended) {
    const jage::test::TempDir dir("detached-end");
    const std::string folder = dir.child("Ein Ordner"), file = dir.child("folder.txt");
    JAGE_CHECK(p::create_directories(folder));
    p::DetachedProgram quick;
    p::DetachedStart how;
    how.working_directory = folder;
    how.watch = &quick;
    const std::string_view args[] = {"folder-child", file};
    int code = -1;
    JAGE_CHECK(!quick.ended(code) && p::launch_detached(p::ProgramClass::Engine, p::executable_path(), args, how) != 0);
    for (const jage::test::HangDeadline wait(60); !quick.ended(code) && wait.open();) p::sleep_ns(5'000'000);
    std::string written;
    JAGE_CHECK(code == 7 && quick.ended(code) && code == 7 && p::read_text(file, written) && p::resolved_path(written) == p::resolved_path(folder));
    p::DetachedProgram missing;
    how.watch = &missing;
    JAGE_CHECK(p::launch_detached(p::ProgramClass::Engine, dir.child("no-such-program.exe"), {}, how) == 0 && !missing.ended(code));
    const std::string gone = dir.child("no such folder");
    how.working_directory = gone;
    JAGE_CHECK(p::launch_detached(p::ProgramClass::Engine, p::executable_path(), args, how) == 0 && !missing.ended(code));
    how.working_directory = folder;
#if !defined(_WIN32)
    p::DetachedProgram held;
    how.watch = &held;
    const std::string_view sleep[] = {"sleep-child"};
    const std::uint32_t pid = p::launch_detached(p::ProgramClass::Engine, p::executable_path(), sleep, how);
    p::DetachedProgram moved = std::move(held);
    JAGE_CHECK(pid != 0 && !moved.ended(code));
    p::ask_process_to_end(pid);
    for (const jage::test::HangDeadline wait(60); !moved.ended(code) && wait.open();) p::sleep_ns(5'000'000);
    JAGE_CHECK(code == 128 + 15);
#endif
}

JAGE_TEST(process, run_process_records_elapsed_ms) {
    const std::string_view args[] = {"brief-sleep"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r) && r.exit_code == 0);
    JAGE_CHECK(r.ran_ms > 0);
}

// A child that fills its stderr pipe while its stdout is open ends, and nothing waits on input it never gets.
JAGE_TEST(process, a_child_that_fills_stderr_while_stdout_is_open_ends_with_both_streams_whole) {
    const std::string_view args[] = {"stderr-flood"};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r) && r.exit_code == 0);
    JAGE_CHECK(r.stdout_text == "input ended\ndone\n");
    JAGE_CHECK(r.stderr_text.size() == 1024u * 1024u && r.stderr_text.find_first_not_of('e') == std::string::npos);
}

// A Process child's output written right before its exit reads whole through the read loop, while run_process children start beside it.
JAGE_TEST(process, a_child_that_writes_only_at_its_exit_reads_whole_beside_run_process_children) {
    const std::string exe = p::executable_path();
    std::string expected;
    for (int i = 0; i < 64; ++i) {
        char line[64];
        std::snprintf(line, sizeof line, "MISSING world/market/%02d: listed but missing\n", i);
        expected += line;
    }
    expected += "64 saves checked, 64 refused\n";
    std::atomic<bool> stop{false};
    std::atomic<int> beside{0}, beside_bad{0};
    std::string first_short;  // written by the flood thread alone, read after its join
    jage::test::Thread flood([&] {
        const std::string_view args[] = {"stderr-flood"};
        constexpr std::size_t kErr = 1024u * 1024u;
        do {
            p::ProcessResult r;
            const bool ran = p::run_process(p::ProgramClass::Engine, exe, args, r);
            const bool out_whole = r.stdout_text == "input ended\ndone\n", err_whole = r.stderr_text.size() == kErr;
            if (!(ran && r.exit_code == 0 && out_whole && err_whole)) {
                if (beside_bad.fetch_add(1, std::memory_order_relaxed) == 0)
                    first_short = "run_process child " + std::to_string(beside.load()) + ": started " + (ran ? "yes" : "no") + ", rc " + std::to_string(r.exit_code) + ", stdout " +
                                  std::to_string(r.stdout_text.size()) + " of 17 bytes" + (out_whole ? "" : " (short: \"" + r.stdout_text + "\")") + ", stderr " +
                                  std::to_string(r.stderr_text.size()) + " of " + std::to_string(kErr) + " bytes" + (err_whole ? "" : " (short)");
            }
            beside.fetch_add(1, std::memory_order_relaxed);
        } while (!stop.load(std::memory_order_acquire));
    });
    int whole = 0;
    std::string first_bad;
    constexpr int kRounds = 40;
    for (int round = 0; round < kRounds; ++round) {
        const std::string_view args[] = {"last-words"};
        p::Process child;
        if (!child.start(p::ProgramClass::Engine, exe, args)) { first_bad = "round " + std::to_string(round) + ": the child did not start"; break; }
        // odd rounds read only after the child ended: its whole output then sits in the pipe
        if (round % 2 == 1)
            for (const jage::test::HangDeadline wait; child.running() && wait.open();) p::sleep_ns(1'000'000);
        std::string out;
        while (child.read(out, 20000)) {}
        const int rc = child.wait(20000);
        if (rc == 1 && out == expected && child.read_error() == 0) ++whole;
        else if (first_bad.empty())
            first_bad = "round " + std::to_string(round) + ": rc=" + std::to_string(rc) + ", " + std::to_string(out.size()) + " of " + std::to_string(expected.size()) + " bytes, read error " + std::to_string(child.read_error());
    }
    stop.store(true, std::memory_order_release);
    flood.join();
    if (!first_bad.empty()) std::printf("    %s\n", first_bad.c_str());
    if (!first_short.empty()) std::printf("    %s\n", first_short.c_str());
    std::printf("    %d of %d reads whole, %d run_process children beside, %d of them not whole\n", whole, kRounds, beside.load(), beside_bad.load());
    JAGE_CHECK(whole == kRounds);
    JAGE_CHECK(beside.load() > 0 && beside_bad.load() == 0);
}

// A parent started with stdout and stderr closed still gives its child whole streams: the pipe ends move above fd 2.
JAGE_TEST(process, a_parent_with_its_standard_streams_closed_gives_the_child_whole_streams) {
#if defined(_WIN32)
    std::printf("    POSIX fds only\n");
#else
    const jage::test::TempDir dir("process-closed-stdio", true);
    const std::string file = p::join(dir.path(), "seen.txt");
    const std::string exe = p::executable_path();
    const std::string_view args[] = {"-c", "exec \"$0\" closed-stdio-parent \"$1\" 1>&- 2>&-", exe, file};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Toolchain, "sh", args, r) && r.exit_code == 0);
    std::string seen;
    JAGE_CHECK(p::read_text(file, seen) && seen == "input ended\ndone\n1048576\n");
#endif
}

// Children started on several threads, each in a folder of its own, run there while the parent's working directory never moves.
JAGE_TEST(process, children_get_their_working_directories_without_moving_the_parents) {
#if defined(_WIN32)
    std::printf("    POSIX working directory; Windows hands lpCurrentDirectory to CreateProcessW\n");
#else
    const jage::test::TempDir base("process-cwd", true);
    constexpr int kThreads = 4, kRuns = 40;
    std::vector<std::string> dirs;
    for (int i = 0; i < kThreads * 2; ++i) {
        const std::string dir = p::join(base.path(), "d" + std::to_string(i));
        JAGE_CHECK(p::create_directories(dir));
        char real[4096];
        JAGE_CHECK(::realpath(dir.c_str(), real) != nullptr);
        dirs.emplace_back(real);
    }
    char buf[4096];
    JAGE_CHECK(::getcwd(buf, sizeof buf) != nullptr);
    const std::string parent(buf);
    std::atomic<bool> stop{false};
    std::atomic<int> samples{0}, parent_moved{0}, wrong{0}, failed{0};
    jage::test::Thread sampler([&] {
        char seen[4096];
        while (!stop.load(std::memory_order_acquire)) {
            if (::getcwd(seen, sizeof seen) == nullptr || parent != seen) parent_moved.fetch_add(1, std::memory_order_relaxed);
            samples.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::vector<jage::test::Thread> spawners;
    for (int t = 0; t < kThreads; ++t)
        spawners.emplace_back([&, t] {
            const std::string_view args[] = {"-P"};
            for (int i = 0; i < kRuns; ++i) {
                const std::string& dir = dirs[static_cast<std::size_t>((t * 2 + i) % (kThreads * 2))];
                p::ProcessResult r;
                if (!p::run_process(p::ProgramClass::Toolchain, "pwd", args, r, dir) || r.exit_code != 0) failed.fetch_add(1, std::memory_order_relaxed);
                else if (r.stdout_text != dir + "\n") wrong.fetch_add(1, std::memory_order_relaxed);
            }
        });
    for (jage::test::Thread& s : spawners) s.join();
    stop.store(true, std::memory_order_release);
    sampler.join();
    JAGE_CHECK(::getcwd(buf, sizeof buf) != nullptr);
    std::printf("    %d children: %d not started, %d in the wrong folder; parent's directory moved in %d of %d samples\n", kThreads * kRuns, failed.load(),
                wrong.load(), parent_moved.load(), samples.load());
    JAGE_CHECK(failed.load() == 0 && wrong.load() == 0);
    JAGE_CHECK(parent_moved.load() == 0 && parent == buf);
#endif
}

namespace {
// Pumps the events until the window is on screen and seen, then up to `settle` seconds more for the foreground the system may give.
bool on_screen(p::WindowId w, p::WindowState& state, double settle) {
    std::vector<p::Event> events;
    const std::int64_t start = p::monotonic_ns();
    const auto seconds = [start] { return static_cast<double>(p::monotonic_ns() - start) / 1e9; };
    double seen_at = -1;
    while (seconds() < 2.0 + settle) {
        if (!p::window_state(w, state)) return false;
        if (state.visible && !state.occluded) {
            if (seen_at < 0) seen_at = seconds();
            if ((state.key && state.app_active) || seconds() - seen_at >= settle) return true;
        }
        p::wait_events(0.01);
        (void)p::poll_events(events);
    }
    return seen_at >= 0;
}
// The session gives a start the foreground: no alert of the system holds it (tools/ci/macos-gui-test.sh).
bool foreground_given() {
    std::string given;
    return p::get_env("JAGE_GUI_FOREGROUND", given) && given == "1";
}
}  // namespace

JAGE_TEST(window, headless_is_safe_and_gui_round_trips_when_a_display_exists) {
    std::vector<p::Event> events;
    JAGE_CHECK(p::poll_events(events) == 0 && events.empty());
    JAGE_CHECK(!p::key_down(p::Key::A) && !p::mouse_down(p::MouseButton::Left));
    JAGE_CHECK(!p::gamepad(99).connected);
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::WindowDesc d; d.title = "jage platform test"; d.width = 320; d.height = 200; d.visible = false;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    std::uint32_t fw = 0, fh = 0;
    p::framebuffer_size(w, fw, fh);
    JAGE_CHECK(fw >= 320 && fh >= 200 && p::dpi_scale(w) >= 1.0f);
    JAGE_CHECK(p::native_surface(w).layer_or_hwnd != nullptr);
    p::set_window_title(w, "renamed");
    p::poll_events(events);
    p::set_clipboard_text("jage-clip");
    std::string clip;
    JAGE_CHECK(p::clipboard_text(clip) && clip == "jage-clip");
    // a window created hidden and shown later is on screen, seen and the key window of the active application, started by a script as this test is
    p::WindowState state;
    JAGE_CHECK(p::window_state(w, state) && !state.visible);
    p::set_input_needs_focus(w, true);
    p::show_window(w, true);
    JAGE_CHECK(on_screen(w, state, foreground_given() ? 2.0 : 0.5));
    JAGE_CHECK(state.visible && !state.occluded && (foreground_given() ? state.key && state.app_active : state.key || !state.app_active));
#if defined(__APPLE__) && TARGET_OS_OSX
    if (state.app_active) {
        JAGE_CHECK(p::window_focused(w));
        const std::uint16_t letter[] = {'a'};
        p::backend::macos_deliver_key_text(w, letter);
        JAGE_CHECK(p::post_native_pointer(w, p::EventType::MouseDown, p::MouseButton::Left, 100, 80));
        (void)p::poll_events(events);
        JAGE_CHECK(p::key_pressed(p::Key::A) && p::mouse_pressed(p::MouseButton::Left));
        p::Event up;
        up.type = p::EventType::KeyUp;
        up.window = w;
        up.key = p::Key::A;
        p::backend::queue_event(up);
        JAGE_CHECK(p::post_native_pointer(w, p::EventType::MouseUp, p::MouseButton::Left, 100, 80));
        (void)p::poll_events(events);
    }
#endif
    p::set_input_needs_focus(w, false);
    std::printf("shown window: visible %d, key %d, application active %d, occluded %d\n", state.visible ? 1 : 0, state.key ? 1 : 0, state.app_active ? 1 : 0, state.occluded ? 1 : 0);
    JAGE_CHECK(state.width == 320 && state.height == 200 && state.scale >= 1.0f && !state.display.empty());
    JAGE_CHECK(!p::window_state(w + 1000, state));
    p::destroy_window(w);
    p::shutdown();
}

namespace {
#if defined(__APPLE__)
// One value of the active application ("pid", "name") as macOS's own tool reports it, empty when it cannot tell.
std::string active_application(std::string_view key) {
    p::ProcessResult front;
    const std::string_view front_args[] = {"front"};
    if (!p::run_process(p::ProgramClass::Toolchain, "/usr/bin/lsappinfo", front_args, front) || front.exit_code != 0) return {};
    std::string asn = front.stdout_text;
    while (!asn.empty() && (asn.back() == '\n' || asn.back() == ' ')) asn.pop_back();
    p::ProcessResult info;
    const std::string_view info_args[] = {"info", "-only", key, asn};
    if (!p::run_process(p::ProgramClass::Toolchain, "/usr/bin/lsappinfo", info_args, info) || info.exit_code != 0) return {};
    const std::size_t eq = info.stdout_text.find('=');
    if (eq == std::string::npos) return {};
    std::string value = info.stdout_text.substr(eq + 1);
    std::erase_if(value, [](char c) { return c == '"' || c == '\n'; });
    return value;
}
std::uint32_t active_application_pid() { return static_cast<std::uint32_t>(std::strtoul(active_application("pid").c_str(), nullptr, 10)); }
#endif
// Pumps this process's events until `pid` owns the front window, at most `seconds`.
bool front_becomes(std::uint32_t pid, double seconds) {
    std::vector<p::Event> events;
    const std::int64_t start = p::monotonic_ns();
    while (p::foreground_process_id() != pid && static_cast<double>(p::monotonic_ns() - start) / 1e9 < seconds) {
        p::wait_events(0.02);
        (void)p::poll_events(events);
    }
    return p::foreground_process_id() == pid;
}
}  // namespace

// Bug: the first window of the editor was larger than a screen of 1280x800, its right edge outside and its status bar under the taskbar.
JAGE_TEST(window, a_window_and_its_frame_fit_into_the_work_area) {
    const auto inside = [](const p::WindowPlace& w, const p::DisplayInfo& d) {
        const double wide = static_cast<double>(w.width) * static_cast<double>(w.units) + w.left + w.right, high = static_cast<double>(w.height) * static_cast<double>(w.units) + w.top + w.bottom;
        return w.x >= d.x && w.y >= d.y && w.x + wide <= static_cast<double>(d.x) + d.width && w.y + high <= static_cast<double>(d.y) + d.height;
    };
    const auto screen = [](std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, float scale = 1.0f, bool primary = true) { return p::DisplayInfo{"a", x, y, width, height, scale, primary}; };
    const auto framed = [](std::int32_t x, std::int32_t y, float units = 1.0f) {
        p::WindowPlace w;
        w.x = x; w.y = y; w.width = 1440; w.height = 900; w.units = units;
        w.left = w.right = w.bottom = static_cast<std::int32_t>(8 * units);
        w.top = static_cast<std::int32_t>(31 * units);
        return w;
    };
    // a taskbar of 48 under the screen, the window where the system opened it
    const p::DisplayInfo laptop[] = {screen(0, 0, 1280, 752)};
    p::WindowPlace w = p::fit_window(framed(8, 8), laptop);
    std::printf("    1280x800: %ux%u at %d,%d\n", w.width, w.height, w.x, w.y);
    JAGE_CHECK(w.width == 1264 && w.height == 713 && w.x == 0 && w.y == 0 && inside(w, laptop[0]));
    const p::DisplayInfo wide[] = {screen(0, 0, 1366, 720)};
    w = p::fit_window(framed(130, 130), wide);
    JAGE_CHECK(w.width == 1350 && w.height == 681 && inside(w, wide[0]));
    // room enough: the asked size, at its place or moved in over the edge it crossed
    const p::DisplayInfo large[] = {screen(0, 0, 1920, 1032)};
    w = p::fit_window(framed(26, 26), large);
    JAGE_CHECK(w.width == 1440 && w.height == 900 && w.x == 26 && w.y == 26);
    w = p::fit_window(framed(900, 400), large);
    JAGE_CHECK(w.width == 1440 && w.height == 900 && w.x == 1920 - 1456 && w.y == 1032 - 939);
    // a scaled screen has fewer points than pixels
    const p::DisplayInfo scaled[] = {screen(0, 0, 1920, 1008, 1.5f)};
    w = p::fit_window(framed(0, 0, 1.5f), scaled);
    JAGE_CHECK(w.width == 1264 && w.height == 633 && inside(w, scaled[0]));
    const p::DisplayInfo quarter[] = {screen(0, 0, 1366, 728, 1.25f)};
    w = p::fit_window(framed(500, 500, 1.25f), quarter);
    JAGE_CHECK(w.width < 1366 * 4 / 5 && w.width > 1050 && w.height > 540 && inside(w, quarter[0]));
    // a menu bar above, only a title bar around the content, points on the desktop
    const p::DisplayInfo mac[] = {screen(0, 25, 1280, 705, 2.0f)};
    p::WindowPlace titled = framed(-80, 25);
    titled.left = titled.right = titled.bottom = 0;
    titled.top = 28;
    w = p::fit_window(titled, mac);
    JAGE_CHECK(w.width == 1280 && w.height == 677 && w.x == 0 && w.y == 25);
    // the display that shows most of it, one on the left of the first as well; none of them: the first
    const p::DisplayInfo two[] = {screen(0, 0, 2560, 1400), p::DisplayInfo{"b", -1280, 200, 1280, 760, 1.0f, false}};
    w = p::fit_window(framed(-1300, 180), two);
    JAGE_CHECK(w.x == -1280 && w.y == 200 && w.width == 1264 && inside(w, two[1]));
    w = p::fit_window(framed(9000, 9000), two);
    JAGE_CHECK(w.width == 1440 && w.height == 900 && inside(w, two[0]));
    // a screen without room for the frame leaves a window, no display leaves it as asked
    const p::DisplayInfo tiny[] = {screen(0, 0, 10, 10)};
    w = p::fit_window(framed(5, 5), tiny);
    JAGE_CHECK(w.width == 1 && w.height == 1 && w.x == 0 && w.y == 0);
    w = p::fit_window(framed(5, 5), {});
    JAGE_CHECK(w.width == 1440 && w.height == 900 && w.x == 5 && w.y == 5);
}

// Bug: a built game's window of 1280x720 was larger than a screen of 1280x800 or 1366x768 with its taskbar; smaller, its picture keeps its shape.
JAGE_TEST(window, a_window_that_keeps_its_shape_gets_smaller_as_a_whole) {
    const auto fitted = [](std::uint32_t width, std::uint32_t height, std::uint32_t area_width, std::uint32_t area_height) {
        p::WindowPlace w;
        w.x = w.y = 8;
        w.width = width; w.height = height;
        w.left = w.right = w.bottom = 8;
        w.top = 31;
        const p::DisplayInfo screen[] = {p::DisplayInfo{"a", 0, 0, area_width, area_height, 1.0f, true}};
        w = p::fit_window(w, screen, true);
        JAGE_CHECK(w.x >= 0 && w.y >= 0 && w.width + static_cast<std::uint32_t>(w.x) + 16 <= area_width && w.height + static_cast<std::uint32_t>(w.y) + 39 <= area_height);
        return std::pair{w.width, w.height};
    };
    JAGE_CHECK(fitted(1280, 720, 1280, 752) == std::pair(1264u, 711u));
    JAGE_CHECK(fitted(1280, 720, 1366, 720) == std::pair(1210u, 681u));
    JAGE_CHECK(fitted(720, 1280, 1366, 720) == std::pair(383u, 681u));
    // room enough: the asked size
    JAGE_CHECK(fitted(1280, 720, 1920, 1032) == std::pair(1280u, 720u) && fitted(333, 217, 1366, 720) == std::pair(333u, 217u));
}

// A raise on macOS that misses names why: the caller was not the active application, the target's windows stayed in the Dock, or the wait ran out.
JAGE_TEST(window, a_missed_raise_names_the_inactive_caller_the_minimised_target_or_the_wait) {
    namespace m = jage::platform::macos;
    JAGE_CHECK(m::raise_miss(false, true) == m::RaiseMiss::CallerInactive && m::raise_miss(false, false) == m::RaiseMiss::CallerInactive);
    JAGE_CHECK(m::raise_miss(true, false) == m::RaiseMiss::Minimised && m::raise_miss(true, true) == m::RaiseMiss::Late);
    JAGE_CHECK(m::raise_miss_text(m::RaiseMiss::Minimised, 42, 7) == "the windows of process 42 are minimised and did not come back within 1.5 s");
    JAGE_CHECK(m::raise_miss_text(m::RaiseMiss::Late, 42, 7) == "the window of process 42 did not come to the front within 1.5 s (the window of process 7 stayed in front)");
    const std::string inactive = m::raise_miss_text(m::RaiseMiss::CallerInactive, 42, 0);
    JAGE_CHECK(inactive.find("macOS kept another window in front of process 42") == 0 && inactive.find("only when the calling application is the active one") != std::string::npos);
}

// A process without a window, or no process, is refused with a reason that names it; with windows, two processes bring each other's window
// in front, each while it is the active one, as a launcher brings a running editor forward (manual 04, "Other processes' windows").
JAGE_TEST(window, another_processes_window_comes_to_the_front_when_the_caller_is_in_front) {
    std::string why;
    JAGE_CHECK(!p::raise_process_window(0, why) && why.find("process 0") != std::string::npos);
    p::Process sleeper;
    const std::string_view sleep_args[] = {"sleep-child"};
    JAGE_CHECK(sleeper.start(p::ProgramClass::Engine, p::executable_path(), sleep_args));
    why.clear();
    JAGE_CHECK(!p::raise_process_window(sleeper.pid(), why) && why.find("process " + std::to_string(sleeper.pid())) != std::string::npos);
    std::printf("    a process without a window: %s\n", why.c_str());
    sleeper.kill();
    (void)sleeper.wait(10000);
#if defined(__linux__) && !defined(__ANDROID__)
    // the session decides before any X call: Wayland refuses whatever runs, an X session needs DISPLAY
    std::string session, wayland, display;
    const bool had_session = p::get_env("XDG_SESSION_TYPE", session), had_wayland = p::get_env("WAYLAND_DISPLAY", wayland), had_display = p::get_env("DISPLAY", display);
    JAGE_CHECK(p::set_env("XDG_SESSION_TYPE", "wayland"));
    JAGE_CHECK(!p::raise_process_window(1, why) && why.find("Wayland grants activation only to the target with an xdg-activation token") == 0);
    JAGE_CHECK(p::set_env("XDG_SESSION_TYPE", "x11") && p::set_env("WAYLAND_DISPLAY", "") && p::set_env("DISPLAY", ""));
    JAGE_CHECK(!p::raise_process_window(1, why) && why.find("no X display") == 0 && p::foreground_process_id() == 0);
    const auto restore = [](std::string_view name, bool had, const std::string& value) { return had ? p::set_env(name, value) : p::unset_env(name); };
    JAGE_CHECK(restore("XDG_SESSION_TYPE", had_session, session) && restore("WAYLAND_DISPLAY", had_wayland, wayland) && restore("DISPLAY", had_display, display));
#endif
    if (!jage::test::windows_allowed()) return;
    if (!p::init()) {
        std::printf("    no window system: the two-window case needs one\n");
        return;
    }
    p::WindowDesc d;
    d.title = "jage raise test parent";
    d.width = 320;
    d.height = 200;
    d.visible = false;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    p::show_window(w, true);
    p::WindowState state;
    JAGE_CHECK(on_screen(w, state, foreground_given() ? 2.0 : 0.5));
    const jage::test::TempDir dir("raise-window", true);
    const std::string stop = p::join(dir.path(), "stop");
    const std::string self = std::to_string(p::current_process_id());
    p::Process child;
    const std::string_view child_args[] = {"raise-child", stop, self};
    JAGE_CHECK(child.start(p::ProgramClass::Engine, p::executable_path(), child_args));
    // the child's lines while this process pumps its own events, so its activation is delivered
    std::string out;
    std::vector<p::Event> events;
    const auto child_says = [&](std::string_view line) {
        const std::int64_t start = p::monotonic_ns();
        while (out.find(line) == std::string::npos || out.back() != '\n') {
            if (!child.read(out, 0) || p::monotonic_ns() - start > 20'000'000'000LL) break;
            p::wait_events(0.02);
            (void)p::poll_events(events);
        }
        return out.find(line) != std::string::npos;
    };
    (void)child_says("raised");
    std::printf("    child: %s", out.c_str());
    const bool child_shown = out.find("shown 1") != std::string::npos;
    if (foreground_given()) {
        JAGE_CHECK(child_shown && out.find("raised 1") != std::string::npos);
        JAGE_CHECK(front_becomes(p::current_process_id(), 3.0));
#if defined(__APPLE__)
        JAGE_CHECK(active_application_pid() == p::current_process_id());
#endif
        // now this process is the active one and brings the child's window in front
        JAGE_CHECK(p::raise_process_window(child.pid(), why));
        JAGE_CHECK(front_becomes(child.pid(), 3.0));
#if defined(__APPLE__)
        JAGE_CHECK(active_application_pid() == child.pid());
#endif
        std::printf("    front after both raises: process %u (the child %u)\n", p::foreground_process_id(), child.pid());
        // the child minimises its window and brings this one forward again; raised now, its window comes back from the Dock or taskbar
        JAGE_CHECK(p::write_text(stop + ".min", "1"));
        JAGE_CHECK(child_says("again 1"));
        std::printf("    child: %s", out.substr(out.find("again")).c_str());
        JAGE_CHECK(front_becomes(p::current_process_id(), 3.0));
#if defined(__APPLE__)
        JAGE_CHECK(active_application_pid() == p::current_process_id());
#endif
        JAGE_CHECK(p::raise_process_window(child.pid(), why));
        JAGE_CHECK(front_becomes(child.pid(), 3.0));
#if defined(__APPLE__)
        JAGE_CHECK(active_application_pid() == child.pid());
#endif
        std::printf("    the minimised child's window came back: front %u\n", p::foreground_process_id());
    } else {
        std::printf("    an alert of the system holds the foreground: neither process can give it away (raise answered: %s)\n",
                    p::raise_process_window(child.pid(), why) ? "raised" : why.c_str());
    }
    JAGE_CHECK(p::write_text(stop, "1"));
    JAGE_CHECK(child.wait(15000) == 0);
    p::destroy_window(w);
    p::shutdown();
}

#if defined(JAGE_TEST_SEND_QUIT)
namespace {
bool quit_windows() {
    if (!jage::test::windows_allowed()) return false;
    const bool display = p::init();
    if (display) p::shutdown();
    else std::printf("    no window system: the quit cases need one\n");
    return display;
}

struct QuitChild {
    p::Process process;
    std::string out;
    bool started = false;
    explicit QuitChild(std::string_view mode) {
        const std::string_view args[] = {"quit-child", mode};
        started = process.start(p::ProgramClass::Engine, p::executable_path(), args) && process.read_until(out, "ready\n", 10000) &&
                  (mode == "menu" || mode.starts_with("fatal") || jage_test_hears_apple_events(process.pid()));  // these get no quit from outside
    }
    ~QuitChild() { if (process.running()) process.kill(); }
    // the exit code within five seconds; a child whose poll_events does not return is killed
    int ends() {
        const int code = process.wait(5000);
        if (code == -1) process.kill();
        while (process.read(out, 200)) {}
        std::printf("    child: exit %d, %s\n", code, out.c_str());
        return code;
    }
};
}  // namespace

// Bug: NSTerminateLater held AppKit in its own event loop inside poll_events, so a quit froze the process for good
JAGE_TEST(window, a_quit_comes_back_from_poll_events_and_can_be_refused_and_asked_again) {
    if (!quit_windows()) return;
    QuitChild user("user");
    JAGE_CHECK(user.started);
    JAGE_CHECK(jage_test_send_quit(user.process.pid(), "") == 0);
    JAGE_CHECK(user.ends() == 0 && user.out.find("quit user") != std::string::npos);

    QuitChild menu("menu");
    JAGE_CHECK(menu.started && menu.ends() == 0 && menu.out.find("quit user") != std::string::npos);

    // the sender of a refused quit hears "user cancelled", and the next quit works
    QuitChild refusing("refuse");
    JAGE_CHECK(refusing.started);
    JAGE_CHECK(jage_test_send_quit(refusing.process.pid(), "", 5) == -128 && refusing.process.running());
    JAGE_CHECK(jage_test_send_quit(refusing.process.pid(), "") == 0);
    JAGE_CHECK(refusing.ends() == 0 && refusing.out.find("refused\nquit user") != std::string::npos);
}

// An unanswered fatal alert closes on its own: the main thread's, and the system's box for a main thread that is blocked. A window opened
// after it gets the front. The GUI job runs this suite last and alone, for a box that kept the front would take the key window from every start.
JAGE_TEST(fatal_alert, an_unanswered_one_closes_on_its_own_and_the_next_window_gets_the_front) {
    if (!jage::test::windows_allowed() || !quit_windows()) return;
    for (const char* mode : {"fatal", "fatal-worker"}) {
        std::string front = active_application("name");
        std::printf("    %s: in front before it: %s\n", mode, front.c_str());
        QuitChild child(mode);
        JAGE_CHECK(child.started);
        std::printf("    in front while it runs:");
        for (const jage::test::HangDeadline open(10); child.process.running() && open.open(); p::sleep_ns(20'000'000)) {
            const std::string now = active_application("name");
            if (now != front) std::printf(" %s", now.c_str());
            front = now;
        }
        std::printf("\n");
        JAGE_CHECK(child.ends() == 0);
        std::printf("    in front after it: %s\n", active_application("name").c_str());

        JAGE_CHECK(p::init());
        p::WindowDesc d;
        d.title = "jage after a fatal alert";
        d.width = 320;
        d.height = 200;
        d.visible = false;
        const p::WindowId w = p::create_window(d);
        JAGE_CHECK(w != 0);
        p::show_window(w, true);
        p::WindowState state;
        JAGE_CHECK(on_screen(w, state, foreground_given() ? 5.0 : 0.5));
        std::printf("    a window opened after it: key %d, application active %d, in front %s\n", state.key ? 1 : 0, state.app_active ? 1 : 0, active_application("name").c_str());
        JAGE_CHECK(!foreground_given() || (state.key && state.app_active));
        p::destroy_window(w);
        p::shutdown();
    }
}

// A logout waits for the process and is not cancelled by it; a quit closes an open alert as its Cancel does
JAGE_TEST(window, a_logout_is_not_cancelled_and_an_open_alert_does_not_hold_a_quit) {
    if (!quit_windows()) return;
    QuitChild logout("user");
    JAGE_CHECK(logout.started);
    JAGE_CHECK(jage_test_send_quit(logout.process.pid(), "rlgo", 5) == 0);
    JAGE_CHECK(logout.ends() == 0 && logout.out.find("quit session") != std::string::npos);

    QuitChild alert("alert");
    JAGE_CHECK(alert.started);
    p::sleep_ns(1'000'000'000);  // the alert opens after the child's line
    JAGE_CHECK(jage_test_send_quit(alert.process.pid(), "") == 0);
    JAGE_CHECK(alert.ends() == 0 && alert.out.find("alert cancelled\nquit user") != std::string::npos);

    // Bug: a SIGTERM only counted while an alert was open, and nobody read the count
    QuitChild signalled("signal");
    JAGE_CHECK(signalled.started);
    p::sleep_ns(1'000'000'000);
    p::ask_process_to_end(signalled.process.pid());
    JAGE_CHECK(signalled.ends() == 0 && signalled.out.find("alert cancelled") != std::string::npos);
}

JAGE_TEST(window, open_documents_apple_event_reaches_the_running_application) {
    if (!quit_windows()) return;
    const jage::test::TempDir dir("platform-open-docs");
    const std::string folder = p::join(dir.path(), "drop project ü€");
    const std::string file = p::join(folder, "scene.json");
    JAGE_CHECK(p::create_directories(folder) && p::write_text(file, "{\"drop\":1}"));
    p::Process child;
    std::string out;
    const std::string_view args[] = {"open-docs-child"};
    const bool started = child.start(p::ProgramClass::Engine, p::executable_path(), args) && child.read_until(out, "ready\n", 10000);
    JAGE_CHECK(started);
    if (!started) return;
    // Multi-item kAEOpenDocuments (folder + file with spaces and Unicode) followed by a single-item event.
    JAGE_CHECK(jage_test_send_open_documents(child.pid(), {folder, file}, 5) == 0);
    JAGE_CHECK(child.read_until(out, "drained\n", 10000));
    JAGE_CHECK(jage_test_send_open_documents(child.pid(), {dir.path()}, 5) == 0);
    JAGE_CHECK(child.read_until(out, "doc " + dir.path() + "\n", 10000));
    JAGE_CHECK(jage_test_send_quit(child.pid(), "") == 0);
    const int code = child.wait(5000);
    if (code == -1) child.kill();
    while (child.read(out, 200)) {}
    std::vector<std::string> docs;
    std::size_t drained = 0;
    std::size_t first_drain_docs = 0;
    for (std::size_t pos = 0; pos < out.size(); ) {
        const std::size_t nl = out.find('\n', pos);
        const std::string line = out.substr(pos, nl == std::string::npos ? out.size() - pos : nl - pos);
        if (line.rfind("doc ", 0) == 0) docs.push_back(line.substr(4));
        else if (line == "drained") {
            if (drained == 0) first_drain_docs = docs.size();
            ++drained;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    // NSURL fileURLWithPath decomposes accented characters on macOS; verify exact folder and file identity on disk.
    bool paths_ok = code == 0 && docs.size() == 3 && first_drain_docs == 2 && drained >= 2 && docs[2] == dir.path();
    if (paths_ok) {
        std::string payload;
        paths_ok = p::is_directory(docs[0]) && p::write_text(p::join(docs[0], "seen.txt"), "ok")
            && p::exists(p::join(folder, "seen.txt")) && docs[0].find("drop project ") != std::string::npos
            && docs[0].find("€") != std::string::npos && docs[1].size() > 11
            && docs[1].compare(docs[1].size() - 11, 11, "/scene.json") == 0
            && p::read_text(docs[1], payload) && payload == "{\"drop\":1}";
    }
    if (!paths_ok) std::printf("    open-docs child: exit %d, docs=%zu first_drain=%zu drained=%zu, out=[%s]\n", code, docs.size(), first_drain_docs, drained, out.c_str());
    JAGE_CHECK(paths_ok);
}
#endif

JAGE_TEST(window, take_opened_documents_delivers_file_urls_in_order_and_drains) {
    JAGE_CHECK(p::take_opened_documents().empty());
#if defined(JAGE_TEST_SEND_QUIT)
    jage_test_deliver_open_documents_offscreen(
        {"file:///tmp/jage%20project%20%C3%BC%E2%82%AC/", "https://example.invalid/ignored", "file:///tmp/second.jage"}, true, false);
    jage_test_deliver_open_documents_offscreen({"file:///tmp/single%20folder/"}, false, false);
    jage_test_deliver_open_documents_offscreen({"file:///tmp/from%20delegate/"}, false, true);
    const std::vector<std::string> docs = p::take_opened_documents();
    JAGE_CHECK(docs.size() == 4);
    if (docs.size() == 4) {
        JAGE_CHECK(docs[0] == "/tmp/jage project ü€");
        JAGE_CHECK(docs[1] == "/tmp/second.jage");
        JAGE_CHECK(docs[2] == "/tmp/single folder");
        JAGE_CHECK(docs[3] == "/tmp/from delegate");
    }
    JAGE_CHECK(p::take_opened_documents().empty());
#endif
}

// A bundled game's application menu: Cmd+Q is its Quit item, which the application delegate turns into a Quit event.
JAGE_TEST(window, a_bundled_games_menu_quits_with_cmd_q) {
    const std::vector<p::AppMenuItem> items = p::application_menu_items("Glimmer & Fall");
#if defined(__APPLE__)
    JAGE_CHECK(items.size() == 4 && items[0].title == "Hide Glimmer & Fall" && items[0].key == "h" && items[2].title == "Show All");
    JAGE_CHECK(items.back().title == "Quit Glimmer & Fall" && items.back().key == "q");
#else
    JAGE_CHECK(items.empty());
#endif
}

namespace {
std::vector<p::Event> of_type(const std::vector<p::Event>& events, p::EventType t, p::WindowId window) {
    std::vector<p::Event> out;
    for (const p::Event& e : events) if (e.type == t && e.window == window) out.push_back(e);
    return out;
}
std::size_t count_for(const std::vector<p::Event>& events, p::EventType t, std::uint32_t gamepad_or_finger, bool finger) {
    std::size_t n = 0;
    for (const p::Event& e : events) if (e.type == t && (finger ? e.touch : e.gamepad) == gamepad_or_finger) ++n;
    return n;
}
const p::TouchPoint* find_touch(std::uint32_t id) {
    for (const p::TouchPoint& t : p::touches()) if (t.id == id) return &t;
    return nullptr;
}
}  // namespace

// reset_injected_input lets the injected keys and buttons go at once; the next poll still brings their releases.
JAGE_TEST(input, reset_injected_input_releases_keys_and_buttons_at_once) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    p::inject_key(0, p::Key::J, true);
    p::inject_mouse_move(0, 10, 10);
    p::inject_mouse_button(0, p::MouseButton::Right, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::J) && p::key_pressed(p::Key::J) && p::mouse_down(p::MouseButton::Right));
    p::reset_injected_input();
    JAGE_CHECK(!p::key_down(p::Key::J) && !p::key_pressed(p::Key::J) && !p::mouse_down(p::MouseButton::Right) && !p::any_key_down());
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_down(p::Key::J) && p::key_released(p::Key::J) && p::mouse_released(p::MouseButton::Right) && !p::mouse_down(p::MouseButton::Right));
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_released(p::Key::J));
}

// The done-when line of the platform layer: a window is open and every input class is read, headless on the null backend and in a session on the real one.
JAGE_TEST(input, every_input_class_is_read_through_injection) {
    p::WindowId w = 0;
    if (jage::test::windows_allowed()) {
        JAGE_CHECK(p::init());
        p::WindowDesc d; d.title = "jage input test"; d.width = 320; d.height = 200;
        w = p::create_window(d);
        JAGE_CHECK(w != 0);
    }
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    // keyboard and text: modifiers follow the modifier keys held, text arrives per code point
    p::inject_key(w, p::Key::LeftShift, true);
    p::inject_key(w, p::Key::W, true);
    p::inject_text(w, "a\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80");
    JAGE_CHECK(!p::key_down(p::Key::W));
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::W) && p::key_down(p::Key::LeftShift));
    const auto downs = of_type(events, p::EventType::KeyDown, w);
    JAGE_CHECK(downs.size() == 2 && downs[1].key == p::Key::W && downs[1].mods.shift && !downs[1].mods.control);
    const auto texts = of_type(events, p::EventType::Text, w);
    JAGE_CHECK(texts.size() == 4 && texts[0].codepoint == 'a' && texts[1].codepoint == 0xE4 && texts[2].codepoint == 0x20AC && texts[3].codepoint == 0x1F600);
    const p::Key held[] = {p::Key::LeftShift, p::Key::Space};
    p::inject_keyboard_state(w, held);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_down(p::Key::W) && p::key_down(p::Key::Space) && p::key_down(p::Key::LeftShift));
    JAGE_CHECK(of_type(events, p::EventType::KeyUp, w).size() == 1 && of_type(events, p::EventType::KeyDown, w).size() == 1);

    // mouse: position, buttons, scroll
    p::inject_mouse_move(w, 120.5f, 80.25f);
    p::inject_mouse_button(w, p::MouseButton::Left, true);
    p::inject_mouse_button(w, p::MouseButton::Right, true);
    p::inject_mouse_button(w, p::MouseButton::Right, false);
    p::inject_scroll(w, 1.0f, -2.0f);
    float mx = 0, my = 0;  // the injected position, read before a real mouse move in the window can replace it
    JAGE_CHECK(p::backend::injected_mouse_position(w, mx, my));
    (void)p::poll_events(events);
    JAGE_CHECK(mx == 120.5f && my == 80.25f && p::mouse_down(p::MouseButton::Left) && !p::mouse_down(p::MouseButton::Right));
    const auto presses = of_type(events, p::EventType::MouseDown, w);
    JAGE_CHECK(presses.size() == 2 && presses[0].x == 120.5f && presses[0].y == 80.25f && presses[1].button == p::MouseButton::Right);
    const auto scrolls = of_type(events, p::EventType::MouseScroll, w);
    JAGE_CHECK(scrolls.size() == 1 && scrolls[0].x == 1.0f && scrolls[0].y == -2.0f);

    // gamepad: a virtual device, its state, its removal
    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad != p::kNoGamepad && pad < p::kMaxGamepads);
    p::GamepadState state;
    state.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    state.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] = true;
    state.axes[static_cast<int>(p::GamepadAxis::LeftX)] = -0.5f;
    state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] = 1.0f;
    JAGE_CHECK(p::inject_gamepad_state(pad, state));
    (void)p::poll_events(events);
    JAGE_CHECK(count_for(events, p::EventType::GamepadConnected, pad, false) == 1);
    const p::GamepadState& read = p::gamepad(pad);
    JAGE_CHECK(read.connected && read.buttons[static_cast<int>(p::GamepadButton::A)] && read.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] && !read.buttons[static_cast<int>(p::GamepadButton::B)]);
    JAGE_CHECK(read.axes[static_cast<int>(p::GamepadAxis::LeftX)] == -0.5f && read.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 1.0f);
    p::remove_virtual_gamepad(pad);
    JAGE_CHECK(!p::inject_gamepad_state(pad, state));
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(pad).connected && count_for(events, p::EventType::GamepadDisconnected, pad, false) == 1);

    // touch: two fingers, one lifts
    p::inject_touch(w, p::TouchPhase::Began, 1, 10.0f, 20.0f, 0.25f);
    p::inject_touch(w, p::TouchPhase::Began, 2, 30.0f, 40.0f);
    p::inject_touch(w, p::TouchPhase::Moved, 1, 12.0f, 22.0f, 0.5f);
    (void)p::poll_events(events);
    JAGE_CHECK(find_touch(1) != nullptr && find_touch(1)->x == 12.0f && find_touch(1)->pressure == 0.5f && find_touch(2) != nullptr && find_touch(2)->y == 40.0f);
    JAGE_CHECK(of_type(events, p::EventType::TouchBegan, w).size() == 2 && of_type(events, p::EventType::TouchMoved, w).size() == 1);
    p::inject_touch(w, p::TouchPhase::Ended, 1, 12.0f, 22.0f);
    (void)p::poll_events(events);
    JAGE_CHECK(find_touch(1) == nullptr && find_touch(2) != nullptr && of_type(events, p::EventType::TouchEnded, w).size() == 1);

    // motion
    p::MotionState sample;
    sample.acceleration[1] = -1.0f;
    sample.rotation_rate[2] = 0.5f;
    sample.gravity[1] = -1.0f;
    JAGE_CHECK(!p::motion().available);
    p::inject_motion(sample);
    (void)p::poll_events(events);
    JAGE_CHECK(p::motion().available && p::motion().acceleration[1] == -1.0f && p::motion().rotation_rate[2] == 0.5f && p::motion().timestamp_ns > 0);
    JAGE_CHECK(of_type(events, p::EventType::Motion, 0).size() == 1);

    // reset releases what is still held
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(!p::key_down(p::Key::Space) && !p::key_down(p::Key::LeftShift) && !p::mouse_down(p::MouseButton::Left) && find_touch(2) == nullptr && !p::motion().available);
    JAGE_CHECK(count_for(events, p::EventType::TouchCancelled, 2, true) == 1);
    if (w != 0) { p::destroy_window(w); p::shutdown(); }
}

// The pointer is where the window's events say: a press carries its own position, and the input frame keeps its events in order.
JAGE_TEST(input, the_pointer_follows_the_window_systems_events_and_a_posted_click_comes_back_through_the_window) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::Event e;
    e.type = p::EventType::MouseMove;
    e.x = 40;
    e.y = 30;
    p::backend::queue_event(e);
    e.type = p::EventType::MouseDown;
    e.x = 50;
    e.y = 60;
    p::backend::queue_event(e);
    (void)p::poll_events(events);
    float x = -1, y = -1;
    JAGE_CHECK(p::pointer_position(0, x, y) && x == 50 && y == 60 && p::mouse_pressed(p::MouseButton::Left));
    JAGE_CHECK(p::frame_events().size() == 2 && p::frame_events()[0].type == p::EventType::MouseMove && p::frame_events()[0].x == 40 && p::frame_events()[1].y == 60);
    e.type = p::EventType::MouseUp;
    p::backend::queue_event(e);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::mouse_down(p::MouseButton::Left) && p::frame_events().size() == 1);
    JAGE_CHECK(!p::post_native_pointer(0, p::EventType::MouseDown, p::MouseButton::Left, 1, 1));  // no window, no window system queue
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage pointer test";
    d.width = 320;
    d.height = 200;
    d.click_through = true;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    // the click goes out once the window system shows the window; the window has the focus where the session gives it, and the click needs none
    p::WindowState state;
    JAGE_CHECK(on_screen(w, state, foreground_given() ? 2.0 : 0));
    JAGE_CHECK(!foreground_given() || state.key);
    (void)p::poll_events(events);
    // through NSApp's or the window's own queue and the backend's translation: the window's event, in points
    JAGE_CHECK(p::post_native_pointer(w, p::EventType::MouseDown, p::MouseButton::Left, 100, 80));
    (void)p::poll_events(events);
    const auto downs = of_type(events, p::EventType::MouseDown, w);
    const auto close_to = [](float got, float want) { return got >= want - 1.0f && got <= want + 1.0f; };
    JAGE_CHECK(downs.size() == 1 && p::mouse_down(p::MouseButton::Left));
    if (downs.size() == 1) JAGE_CHECK(close_to(downs[0].x, 100) && close_to(downs[0].y, 80) && downs[0].button == p::MouseButton::Left);
    JAGE_CHECK(p::pointer_position(w, x, y) && close_to(x, 100) && close_to(y, 80));
    JAGE_CHECK(p::post_native_pointer(w, p::EventType::MouseUp, p::MouseButton::Left, 100, 80));
    (void)p::poll_events(events);
    JAGE_CHECK(of_type(events, p::EventType::MouseUp, w).size() == 1 && !p::mouse_down(p::MouseButton::Left));
    std::printf("posted click: %zu down at %g %g, window focused %d, scale %g\n", downs.size(), static_cast<double>(x), static_cast<double>(y), p::window_focused(w) ? 1 : 0, static_cast<double>(p::dpi_scale(w)));
    p::destroy_window(w);
    p::shutdown();
}

JAGE_TEST(input, the_first_show_opens_the_game_gate_when_the_application_becomes_active) {
    using T = p::EventType;
    std::vector<p::Event> events;
    p::set_input_needs_focus(0, true);
    p::GamepadState pad;
    pad.connected = true;
    pad.buttons[0] = true;
    p::backend::set_gamepad(0, pad);
    const auto frame = [&] {
        p::Event e;
        e.type = T::KeyDown;
        e.key = p::Key::W;
        p::backend::queue_event(e);
        e.type = T::MouseDown;
        p::backend::queue_event(e);
        (void)p::backend::drain_events(events);
    };
    p::macos::WindowFocus focus;
    focus.first_show(1);
    JAGE_CHECK(focus.pending() == 1);
    focus.finish_show(1, true, false, [] { return false; });
    (void)p::backend::drain_events(events);
    JAGE_CHECK(focus.pending() == 0 && of_type(events, T::WindowFocus, 1).empty());
    for (const bool already_key : {false, true}) {
        p::backend::window_deactivated(0);
        bool requested = false;
        const auto make_key = [&] { requested = true; return true; };
        focus.first_show(1);
        focus.first_show(0);
        focus.finish_show(1, true, false, make_key);
        JAGE_CHECK(!requested);
        if (!already_key) {
            focus.finish_show(0, false, false, make_key);
            frame();
            JAGE_CHECK(!requested && !p::key_down(p::Key::W) && !p::mouse_down(p::MouseButton::Left) && !p::gamepad(0).buttons[0]);
        }
        focus.finish_show(0, true, already_key, make_key);
        frame();
        JAGE_CHECK(requested == !already_key && of_type(events, T::WindowFocus, 0).size() == 1);
        JAGE_CHECK(p::key_pressed(p::Key::W) && p::mouse_pressed(p::MouseButton::Left) && p::gamepad(0).buttons[0]);
        focus.became_key(0);
        (void)p::backend::drain_events(events);
        JAGE_CHECK(of_type(events, T::WindowFocus, 0).empty());

        focus.resigned(0);
        p::Event blur;
        blur.type = T::WindowBlur;
        p::backend::queue_event(blur);
        requested = false;
        focus.finish_show(0, true, false, make_key);
        frame();
        JAGE_CHECK(!requested && !p::key_down(p::Key::W) && !p::mouse_down(p::MouseButton::Left) && !p::gamepad(0).buttons[0]);
    }
    p::backend::set_gamepad(0, {});
    p::set_input_needs_focus(0, false);
    (void)p::backend::drain_events(events);
}

// A window that loses the focus: an up for every held key and button follows its WindowBlur, its fingers are cancelled, and what the
// window system sends for it is dropped until it has the focus again; a pointer that leaves and returns is no motion.
JAGE_TEST(input, a_window_without_the_focus_holds_nothing_and_takes_no_input_until_it_returns) {
    using T = p::EventType;
    std::vector<p::Event> events;
    p::pin_device_class(p::DeviceClass::KeyboardMouse);  // the counted polls carry no class change, whatever class the earlier cases left
    (void)p::poll_events(events);
    const auto os = [](T type, p::Key key = p::Key::Unknown, float x = 0, float y = 0) {
        p::Event e;
        e.type = type;
        e.key = key;
        e.x = x;
        e.y = y;
        e.touch = 7;
        p::backend::queue_event(e);
    };
    os(T::KeyDown, p::Key::A);
    os(T::MouseMove, p::Key::Unknown, 10, 10);
    os(T::MouseDown, p::Key::Unknown, 10, 10);
    os(T::TouchBegan, p::Key::Unknown, 5, 5);
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::A) && p::mouse_down(p::MouseButton::Left) && p::touches().size() == 1);
    p::set_input_needs_focus(0, true);  // as a player's game window
    os(T::MouseMove, p::Key::Unknown, 30, 10);
    os(T::WindowBlur);
    (void)p::poll_events(events);
    JAGE_CHECK(events.size() == 5);
    if (events.size() == 5) {
        JAGE_CHECK(events[1].type == T::WindowBlur && events[2].type == T::KeyUp && events[2].key == p::Key::A);
        JAGE_CHECK(events[3].type == T::MouseUp && events[3].x == 30 && events[3].y == 10 && events[4].type == T::TouchCancelled && events[4].touch == 7);
    }
    JAGE_CHECK(!p::key_down(p::Key::A) && p::key_released(p::Key::A) && !p::mouse_down(p::MouseButton::Left) && p::mouse_released(p::MouseButton::Left) && p::touches().empty());
    float dx = 1, dy = 1, sx = 1, sy = 1, x = 0, y = 0;
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 0 && dy == 0);
    // while it is away the window system's keys, moves and wheel are dropped; injected input does not depend on the focus
    os(T::KeyDown, p::Key::B);
    os(T::MouseMove, p::Key::Unknown, 99, 99);
    os(T::MouseScroll, p::Key::Unknown, 0, 3);
    p::inject_key(0, p::Key::C, true);
    (void)p::poll_events(events);
    p::frame_scroll(sx, sy);
    JAGE_CHECK(events.size() == 1 && events[0].injected && !p::key_down(p::Key::B) && p::key_down(p::Key::C) && sy == 0);
    JAGE_CHECK(p::pointer_position(0, x, y) && x == 30 && y == 10);
    // back: input arrives again, and the first move is no motion from where the pointer was
    os(T::WindowFocus);
    os(T::KeyDown, p::Key::B);
    os(T::MouseMove, p::Key::Unknown, 300, 200);
    (void)p::poll_events(events);
    p::frame_motion(dx, dy);
    JAGE_CHECK(p::key_down(p::Key::B) && p::key_pressed(p::Key::B) && dx == 0 && dy == 0);
    // the pointer leaves with no button down and returns elsewhere: its position holds while it is out, the return is no motion
    os(T::MouseLeave);
    (void)p::poll_events(events);
    JAGE_CHECK(p::pointer_position(0, x, y) && x == 300 && y == 200);
    os(T::MouseEnter);
    os(T::MouseMove, p::Key::Unknown, 20, 40);
    (void)p::poll_events(events);
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 0 && dy == 0 && p::pointer_position(0, x, y) && x == 20 && y == 40);
    os(T::MouseMove, p::Key::Unknown, 25, 40);
    (void)p::poll_events(events);
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 5 && dy == 0);
    // a key-up that never came (a system shortcut's UI took the keyboard): the keyboard is asked, and what it does not hold goes up
    const p::backend::KeyboardProbe before = p::backend::set_keyboard_probe({[] { return p::Modifiers{}; }, [](p::Key) { return false; }});
    p::backend::ask_keyboard();
    (void)p::poll_events(events);
    (void)p::backend::set_keyboard_probe(before);
    JAGE_CHECK(!p::key_down(p::Key::B) && p::key_released(p::Key::B) && p::key_down(p::Key::C));
    p::reset_injected_input();
    (void)p::poll_events(events);
    // a splash covers the game: what is held is let go and nothing the window system sends is input until the game shows
    os(T::KeyDown, p::Key::D);
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::D));
    p::suspend_input(true);
    JAGE_CHECK(!p::key_down(p::Key::D));
    os(T::KeyDown, p::Key::E);
    os(T::MouseDown, p::Key::Unknown, 5, 5);
    p::inject_key(0, p::Key::F, true);
    (void)p::poll_events(events);
    JAGE_CHECK(events.size() == 1 && !p::key_down(p::Key::E) && !p::mouse_down(p::MouseButton::Left) && p::key_down(p::Key::F));
    p::suspend_input(false);
    os(T::KeyDown, p::Key::E);
    (void)p::poll_events(events);
    JAGE_CHECK(p::key_down(p::Key::E) && p::key_pressed(p::Key::E));
    os(T::KeyUp, p::Key::E);
    p::reset_injected_input();
    (void)p::poll_events(events);
    // a window that did not ask (an editor's) keeps what the desktop sends to a window in the background
    p::set_input_needs_focus(0, false);
    os(T::WindowBlur);
    os(T::MouseScroll, p::Key::Unknown, 0, 2);
    os(T::WindowFocus);
    (void)p::poll_events(events);
    p::frame_scroll(sx, sy);
    JAGE_CHECK(events.size() == 3 && sy == 2);
    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(events);
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage focus test";
    d.width = 320;
    d.height = 200;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    (void)p::poll_events(events);
    if (!p::window_focused(w)) {
        std::printf("focus: the window did not become key, the resign-key case did not run\n");
    } else {
        p::inject_key(w, p::Key::A, true);
        (void)p::poll_events(events);
        JAGE_CHECK(p::key_down(p::Key::A));
        p::show_window(w, false);  // ordered out, the window resigns key as when another one takes the keyboard
        (void)p::poll_events(events);
        const auto ups = of_type(events, T::KeyUp, w);
        JAGE_CHECK(of_type(events, T::WindowBlur, w).size() == 1 && !p::key_down(p::Key::A) && ups.size() == 1);
        std::printf("focus: resign key gave %zu blur, %zu key up\n", of_type(events, T::WindowBlur, w).size(), ups.size());
    }
    p::destroy_window(w);
    p::shutdown();
}

namespace keyboard_now {
p::Modifiers mods;
bool keys[static_cast<int>(p::Key::Count)] = {};
p::Modifiers modifiers() { return mods; }
bool key(p::Key k) { return keys[static_cast<int>(k)]; }
}  // namespace keyboard_now

// A system screenshot shortcut (Cmd+Shift+3, 4, 5) takes key-ups the window never gets: what the keyboard no longer holds goes up.
JAGE_TEST(input, a_screenshot_shortcut_leaves_no_key_held_that_the_keyboard_let_go) {
    using T = p::EventType;
    using K = p::Key;
    namespace now = keyboard_now;
    std::vector<p::Event> events;
    p::pin_device_class(p::DeviceClass::KeyboardMouse);
    (void)p::poll_events(events);
    const p::backend::KeyboardProbe before = p::backend::set_keyboard_probe({&now::modifiers, &now::key});
    const p::WindowId w = 3;
    std::int64_t clock_ns = 1'000'000'000;
    const auto poll = [&](std::int64_t ms = 16) {
        clock_ns += ms * 1'000'000;
        p::set_input_timestamp(clock_ns);
        (void)p::poll_events(events);
    };
    const auto os = [&](T type, K key) {
        p::Event e;
        e.type = type;
        e.window = w;
        e.key = key;
        p::backend::queue_event(e);
    };
    // the keyboard and the window system agree: A moves the character, Command and Shift go down for the shortcut
    const auto press_shortcut = [&](bool a) {
        now::mods = p::Modifiers{};
        now::mods.shift = now::mods.super = true;
        now::keys[static_cast<int>(K::A)] = a;
        if (a) os(T::KeyDown, K::A);
        os(T::KeyDown, K::LeftSuper);
        os(T::KeyDown, K::LeftShift);
        poll();
        JAGE_CHECK(p::key_down(K::LeftSuper) && p::key_down(K::LeftShift) && p::key_down(K::A) == a);
    };
    const auto none_held = [] { return !p::any_key_down(); };
    // Cmd+Shift+4: the crosshair takes the keyboard, the ups of Command and Shift never come; A is let go later under the crosshair
    press_shortcut(true);
    now::mods = p::Modifiers{};
    poll();
    JAGE_CHECK(p::key_down(K::LeftShift) && events.empty());  // a denial younger than 50 ms may be an up event on its way
    poll(50);
    const auto ups = of_type(events, T::KeyUp, w);
    std::printf("Cmd+Shift+4 with A: %zu ups once Command and Shift are let go, A down %d\n", ups.size(), p::key_down(K::A) ? 1 : 0);
    JAGE_CHECK(ups.size() == 2 && !p::key_down(K::LeftSuper) && p::key_released(K::LeftShift) && p::key_down(K::A));
    now::keys[static_cast<int>(K::A)] = false;
    poll();
    JAGE_CHECK(none_held() && p::key_released(K::A) && of_type(events, T::KeyUp, w).size() == 1);
    poll();
    JAGE_CHECK(events.empty());
    // without a key held the shortcut leaves neither Command nor Shift held
    press_shortcut(false);
    now::mods = p::Modifiers{};
    poll();
    poll(50);
    JAGE_CHECK(none_held());
    // Cmd+Shift+3: A's up goes to the system, Command's comes, and the backend asks the keyboard
    press_shortcut(true);
    now::mods = p::Modifiers{};
    now::keys[static_cast<int>(K::A)] = false;
    os(T::KeyUp, K::LeftShift);
    os(T::KeyUp, K::LeftSuper);
    p::backend::ask_keyboard();
    poll();
    JAGE_CHECK(none_held() && p::key_released(K::A));
    // Cmd+Shift+5: the overlay is a window of its own and takes the keyboard; back in the window nothing is held
    press_shortcut(true);
    os(T::WindowBlur, K::Unknown);
    poll();
    JAGE_CHECK(none_held());
    now::mods = p::Modifiers{};
    now::keys[static_cast<int>(K::A)] = false;
    os(T::WindowFocus, K::Unknown);
    p::backend::ask_keyboard();
    poll();
    JAGE_CHECK(none_held() && of_type(events, T::KeyUp, w).empty());
    // without Input Monitoring the keyboard says nothing of A: held through the Command chord whose ups the crosshair took, it goes up
    (void)p::backend::set_keyboard_probe({&now::modifiers, nullptr});
    p::inject_key(w, K::D, true);
    press_shortcut(true);
    now::mods = p::Modifiers{};
    poll();
    poll(50);
    JAGE_CHECK(!p::key_down(K::A) && !p::key_down(K::LeftShift) && p::key_down(K::D));  // injected keys are no keyboard's
    p::inject_key(w, K::D, false);
    // without it, Cmd+Shift+3 with A held: the 3 never reaches the window, the Command up asks, A goes up
    press_shortcut(true);
    now::mods = p::Modifiers{};
    os(T::KeyUp, K::LeftShift);
    os(T::KeyUp, K::LeftSuper);
    p::backend::ask_keyboard();
    poll();
    JAGE_CHECK(none_held());
    // without it, an ordinary chord keeps W: fly with W, Cmd+Z, Command let go while W stays held (the repeat went to Z)
    os(T::KeyDown, K::W);
    poll();
    now::mods.super = true;
    os(T::KeyDown, K::LeftSuper);
    poll();
    os(T::KeyDown, K::Z);
    poll();
    os(T::KeyUp, K::Z);
    poll();
    now::mods = p::Modifiers{};
    os(T::KeyUp, K::LeftSuper);
    p::backend::ask_keyboard();
    poll();
    poll(100);
    std::printf("W held through Cmd+Z without Input Monitoring: W down %d, %zu ups of W\n", p::key_down(K::W) ? 1 : 0, of_type(events, T::KeyUp, w).size());
    JAGE_CHECK(p::key_down(K::W) && !p::key_released(K::W));
    // at 1000 polls a second W stays held through Shift taps whose up event comes 3 polls after the system's state, each up once
    int dropped = 0;
    std::size_t shift_ups = 0;
    for (int frame = 0; frame < 600; ++frame) {
        const int at = frame % 100;
        if (at == 10) { now::mods.shift = true; os(T::KeyDown, K::LeftShift); }
        if (at == 60) now::mods.shift = false;
        if (at == 63) os(T::KeyUp, K::LeftShift);
        poll(1);
        for (const p::Event& e : events) shift_ups += e.type == T::KeyUp && e.key == K::LeftShift ? 1 : 0;
        if (!p::key_down(K::W) || p::key_released(K::W)) ++dropped;
    }
    std::printf("W held through 6 Shift taps at 1000 polls a second without Input Monitoring: %d of 600 polls without W, %zu Shift ups\n", dropped, shift_ups);
    JAGE_CHECK(dropped == 0 && shift_ups == 6 && !p::key_down(K::LeftShift));
    // a Shift up the system took is let go after 50 ms; its event coming late after all is dropped, not handed out twice
    now::mods.shift = true;
    os(T::KeyDown, K::LeftShift);
    poll(1);
    now::mods.shift = false;
    shift_ups = 0;
    for (int frame = 0; frame < 80; ++frame) {
        if (frame == 70) os(T::KeyUp, K::LeftShift);
        poll(1);
        for (const p::Event& e : events) shift_ups += e.type == T::KeyUp && e.key == K::LeftShift ? 1 : 0;
    }
    JAGE_CHECK(shift_ups == 1 && !p::key_down(K::LeftShift) && p::key_down(K::W));
    os(T::KeyUp, K::W);
    poll();
    // a system that answers no modifier at all is not believed: Shift stays down
    (void)p::backend::set_keyboard_probe({&now::modifiers, &now::key});
    os(T::KeyDown, K::LeftShift);
    poll();
    poll(100);
    JAGE_CHECK(p::key_down(K::LeftShift));
    os(T::KeyUp, K::LeftShift);
    (void)p::backend::set_keyboard_probe(before);
    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(events);
}

// After shutdown() the window system's pads are not polled: a later case's scripted hardware pad is what poll_events reads.
JAGE_TEST(input, after_shutdown_the_window_systems_pads_are_not_polled_until_the_next_init) {
    std::vector<p::Event> events;
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage shutdown test";
    d.width = 320;
    d.height = 200;
    d.visible = false;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    (void)p::poll_events(events);
    p::destroy_window(w);
    p::shutdown();
    JAGE_CHECK(p::create_window(d) == 0);
    p::GamepadState hw;
    hw.connected = true;
    hw.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    p::backend::set_gamepad(0, hw);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).connected && p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::A)]);
    p::backend::set_gamepad(0, p::GamepadState{});
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(0).connected);
}

// A locked cursor: the window's moves are relative motion and leave the pointer where it stood; the lock goes with the focus and comes back with it.
JAGE_TEST(input, a_locked_cursor_reports_motion_and_follows_the_focus) {
    using T = p::EventType;
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const auto os = [](T type, float x = 0, float y = 0) {
        p::Event e;
        e.type = type;
        e.x = x;
        e.y = y;
        p::backend::queue_event(e);
    };
    os(T::MouseMove, 50, 60);
    (void)p::poll_events(events);
    bool visible = false;
    JAGE_CHECK(p::cursor_mode(0, &visible) == p::CursorMode::None && visible && !p::cursor_captured(0));
    p::set_cursor_mode(0, p::CursorMode::Locked);
    JAGE_CHECK(p::cursor_captured(0) && p::cursor_mode(0) == p::CursorMode::Locked);
    os(T::MouseMove, 3, 4);
    os(T::MouseMove, 2, -1);
    p::inject_mouse_move(0, 10, 10);
    (void)p::poll_events(events);
    float dx = 0, dy = 0, x = 0, y = 0;
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 15 && dy == 13 && p::pointer_position(0, x, y) && x == 50 && y == 60);
    // the focus goes: the cursor is free, a move is a position again and no motion; what was asked for stays asked for
    os(T::WindowBlur);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::cursor_captured(0) && p::cursor_mode(0) == p::CursorMode::Locked);
    p::inject_mouse_move(0, 100, 100);
    (void)p::poll_events(events);
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 0 && dy == 0 && p::pointer_position(0, x, y) && x == 100 && y == 100);
    // and comes back: locked again
    os(T::WindowFocus);
    (void)p::poll_events(events);
    JAGE_CHECK(p::cursor_captured(0));
    os(T::MouseMove, 1, 1);
    (void)p::poll_events(events);
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 1 && dy == 1 && p::pointer_position(0, x, y) && x == 100 && y == 100);
    p::set_cursor_mode(0, p::CursorMode::Confined, false);
    JAGE_CHECK(!p::cursor_captured(0) && p::cursor_mode(0, &visible) == p::CursorMode::Confined && !visible);
    p::set_cursor_mode(0, p::CursorMode::None);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

namespace {
void queue_move(float x, float y) {
    p::Event e;
    e.type = p::EventType::MouseMove;
    e.x = x;
    e.y = y;
    p::backend::queue_event(e);
}
// The next poll's motion.
bool moved_by(float x, float y) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    float dx = 0, dy = 0;
    p::frame_motion(dx, dy);
    if (dx != x || dy != y) std::printf("    the frame moved by %g %g, not by %g %g\n", static_cast<double>(dx), static_cast<double>(dy), static_cast<double>(x), static_cast<double>(y));
    return dx == x && dy == y;
}
bool pointer_at(float x, float y) {
    float px = 0, py = 0;
    const bool known = p::pointer_position(0, px, py);
    if (!known || px != x || py != y) std::printf("    the pointer is at %g %g, not at %g %g\n", static_cast<double>(px), static_cast<double>(py), static_cast<double>(x), static_cast<double>(y));
    return known && px == x && py == y;
}
}  // namespace

// Bug: a camera jumped by a place queued before the lock, and the pointer to a motion queued before the unlock.
JAGE_TEST(input, a_move_queued_before_the_lock_changes_is_no_jump_after_it) {
    p::restart_pointer_motion();
    queue_move(50, 60);
    JAGE_CHECK(moved_by(0, 0));
    queue_move(55, 60);
    JAGE_CHECK(moved_by(5, 0) && pointer_at(55, 60));
    queue_move(400, 300);
    p::set_cursor_mode(0, p::CursorMode::Locked);
    JAGE_CHECK(moved_by(0, 0));
    queue_move(7, 8);
    JAGE_CHECK(moved_by(7, 8));
    queue_move(3, 4);
    p::set_cursor_mode(0, p::CursorMode::None);
    JAGE_CHECK(moved_by(3, 4) && pointer_at(55, 60));
    queue_move(700, 60);
    JAGE_CHECK(moved_by(0, 0) && pointer_at(700, 60));
    queue_move(702, 60);
    JAGE_CHECK(moved_by(2, 0));
}

// Bug: a place injected under a lock counted as the motion. The first one is a start, a fast way passes whole, and a script's move stays motion.
JAGE_TEST(input, a_place_injected_under_a_lock_moves_by_the_way_from_the_last_one) {
    p::set_cursor_mode(0, p::CursorMode::Locked);
    p::inject_pointer_place(0, 960, 540);
    JAGE_CHECK(moved_by(0, 0));
    p::inject_pointer_place(0, 4960, 540);
    JAGE_CHECK(moved_by(4000, 0));
    JAGE_CHECK(p::frame_events().size() == 1 && p::frame_events()[0].relative && p::frame_events()[0].x == 4000);
    p::inject_pointer_place(0, 4960, 540);
    JAGE_CHECK(moved_by(0, 0));
    p::inject_mouse_move(0, 7, 8);
    JAGE_CHECK(moved_by(7, 8));
    p::set_cursor_mode(0, p::CursorMode::None);
    p::reset_injected_input();
    JAGE_CHECK(moved_by(0, 0));
}

// Bug: the first place of an attached client was compared with where the person's mouse stood.
JAGE_TEST(input, the_way_between_two_pointers_or_two_readers_is_no_motion) {
    p::restart_pointer_motion();
    queue_move(100, 100);
    JAGE_CHECK(moved_by(0, 0));
    p::inject_mouse_move(0, 600, 400);
    JAGE_CHECK(moved_by(0, 0));
    queue_move(104, 100);
    JAGE_CHECK(moved_by(4, 0));
    p::inject_mouse_move(0, 610, 400);
    JAGE_CHECK(moved_by(10, 0));
    p::restart_injected_pointer();
    p::inject_mouse_move(0, 50, 50);
    JAGE_CHECK(moved_by(0, 0));
    p::inject_mouse_move(0, 60, 50);
    JAGE_CHECK(moved_by(10, 0));
    queue_move(110, 100);
    JAGE_CHECK(moved_by(6, 0));
    p::restart_pointer_motion();
    float dx = 1, dy = 1;
    p::frame_motion(dx, dy);
    JAGE_CHECK(dx == 0 && dy == 0);
    queue_move(900, 100);
    JAGE_CHECK(moved_by(0, 0));
    queue_move(901, 100);
    JAGE_CHECK(moved_by(1, 0));
    p::reset_injected_input();
    JAGE_CHECK(moved_by(0, 0));
}

JAGE_TEST(input, cursor_shapes_round_trip_and_stay_hidden_while_hidden_or_captured) {
    constexpr p::CursorShape kAll[] = {
        p::CursorShape::Arrow, p::CursorShape::Text, p::CursorShape::Hand,
        p::CursorShape::ResizeHorizontal, p::CursorShape::ResizeVertical,
        p::CursorShape::ResizeDiagNWSE, p::CursorShape::ResizeDiagNESW,
        p::CursorShape::Move, p::CursorShape::NotAllowed,
        p::CursorShape::Crosshair, p::CursorShape::Pen, p::CursorShape::Pin,
    };
    JAGE_CHECK(std::size(kAll) == static_cast<std::size_t>(p::CursorShape::Count));

    // Linux X11 mapping table covers every shape with distinct freedesktop theme names and valid glyphs
    std::vector<std::string_view> names;
    for (const p::CursorShape shape : kAll) {
        const p::x11::CursorMapping m = p::x11::cursor_mapping(shape);
        JAGE_CHECK(!m.theme_name.empty() && !m.fallback_name.empty());
        JAGE_CHECK(std::find(names.begin(), names.end(), m.theme_name) == names.end());
        names.push_back(m.theme_name);
    }

    // Window 0 (always runs headless on macOS, Windows and Linux)
    JAGE_CHECK(p::cursor_shape(0) == p::CursorShape::Arrow);
    for (const p::CursorShape shape : kAll) {
        p::set_cursor_shape(0, shape);
        JAGE_CHECK(p::cursor_shape(0) == shape);
    }
    // Hidden cursor keeps its shape state while staying hidden
    p::set_cursor_mode(0, p::CursorMode::None, false);
    for (const p::CursorShape shape : kAll) {
        p::set_cursor_shape(0, shape);
        bool vis = true;
        JAGE_CHECK(p::cursor_shape(0) == shape && p::cursor_mode(0, &vis) == p::CursorMode::None && !vis);
    }
    // Captured (locked) cursor keeps its shape state while staying captured
    p::set_cursor_mode(0, p::CursorMode::Locked);
    for (const p::CursorShape shape : kAll) {
        p::set_cursor_shape(0, shape);
        JAGE_CHECK(p::cursor_shape(0) == shape && p::cursor_captured(0));
    }
    p::set_cursor_mode(0, p::CursorMode::None, true);
    p::set_cursor_shape(0, p::CursorShape::Arrow);
    JAGE_CHECK(!p::cursor_captured(0) && p::cursor_shape(0) == p::CursorShape::Arrow);

    // Live OS window check when the GUI job allows windows (macOS, Windows, Linux X11)
    if (!jage::test::windows_allowed() || !p::init()) return;
    p::WindowDesc d;
    d.title = "jage cursor test";
    d.width = 240;
    d.height = 160;
    d.visible = false;
    d.resizable = false;  // a resizable window leaves its shape to the system where the pointer happens to lie on its frame
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    if (w == 0) return;
    JAGE_CHECK(p::cursor_shape(w) == p::CursorShape::Arrow);
    for (const p::CursorShape shape : kAll) {
        p::set_cursor_shape(w, shape);
        JAGE_CHECK(p::cursor_shape(w) == shape);
#if defined(__APPLE__)
        JAGE_CHECK(p::backend::native_cursor_matches_shape(w));
#endif
    }
    p::set_cursor_mode(w, p::CursorMode::None, false);
    for (const p::CursorShape shape : {p::CursorShape::Text, p::CursorShape::ResizeHorizontal, p::CursorShape::Hand}) {
        p::set_cursor_shape(w, shape);
        bool vis = true;
        JAGE_CHECK(p::cursor_shape(w) == shape && !p::cursor_captured(w) && p::cursor_mode(w, &vis) == p::CursorMode::None && !vis);
#if defined(__APPLE__) || defined(_WIN32)
        JAGE_CHECK(p::backend::native_cursor_hidden());
#endif
    }
    p::set_cursor_mode(w, p::CursorMode::Locked);
    for (const p::CursorShape shape : {p::CursorShape::ResizeVertical, p::CursorShape::Move}) {
        p::set_cursor_shape(w, shape);
        JAGE_CHECK(p::cursor_shape(w) == shape && p::cursor_captured(w));
#if defined(__APPLE__) || defined(_WIN32)
        JAGE_CHECK(p::backend::native_cursor_hidden());
#endif
    }
    p::set_cursor_mode(w, p::CursorMode::None, true);
    JAGE_CHECK(!p::cursor_captured(w) && !p::backend::native_cursor_hidden() && p::cursor_shape(w) == p::CursorShape::Move);
    p::destroy_window(w);
    JAGE_CHECK(p::cursor_shape(w) == p::CursorShape::Arrow);
    p::shutdown();
}

namespace {
// a reader thread's count passing `past` is the state a race test waits for; only a hang reaches the minute
constexpr std::int64_t kReaderHangNs = 60'000'000'000;
bool reads_pass(const std::atomic<std::uint64_t>& reads, std::uint64_t past, std::string_view what) {
    const std::int64_t began = p::monotonic_ns();
    while (reads.load(std::memory_order_relaxed) <= past && p::monotonic_ns() - began < kReaderHangNs) std::this_thread::yield();
    (void)jage::test::hang_guard(what, static_cast<double>(p::monotonic_ns() - began) / 1e9, 60, "s");
    return reads.load(std::memory_order_relaxed) > past;
}
bool injecting(int i, int at_least, const std::atomic<std::uint64_t>& reads, std::uint64_t first, std::int64_t began) {
    return i < at_least || (reads.load(std::memory_order_relaxed) <= first && p::monotonic_ns() - began < kReaderHangNs);
}
}  // namespace

JAGE_TEST(input, concurrent_poll_and_input_queries_do_not_race) {
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad != p::kNoGamepad);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    jage::test::Thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            (void)p::key_down(p::Key::A);
            (void)p::key_pressed(p::Key::A);
            (void)p::key_released(p::Key::A);
            (void)p::any_key_down();
            (void)p::any_key_pressed();
            (void)p::any_key_released();
            (void)p::mouse_down(p::MouseButton::Left);
            (void)p::mouse_pressed(p::MouseButton::Left);
            (void)p::mouse_released(p::MouseButton::Left);
            (void)p::native_key_down(1015);
            (void)p::native_key_pressed(1015);
            (void)p::native_key_released(1015);
            float sx = 0, sy = 0, dx = 0, dy = 0;
            p::frame_scroll(sx, sy);
            p::frame_motion(dx, dy);
            (void)p::frame_text_copy();
            (void)p::gamepad_snapshot(pad);
            (void)p::gamepad_pressed(pad, p::GamepadButton::A);
            (void)p::gamepad_released(pad, p::GamepadButton::A);
            p::PointerState pt;
            (void)p::pointer_count(0);
            (void)p::pointer_at(0, 0, 100, 100, 1.0f, pt);
            (void)p::pointer_by_id(0, 7, 100, 100, 1.0f, pt);
            (void)p::input_frame();
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    JAGE_CHECK(reads_pass(reads, 0, "platform.input the reader's first read"));
    std::uint64_t first = 0;
    const std::int64_t began = p::monotonic_ns();
    for (int i = 0; injecting(i, 400, reads, first, began); ++i) {
        const bool down = (i & 1) == 0;
        p::inject_key(0, p::Key::A, down);
        p::inject_mouse_button(0, p::MouseButton::Left, down);
        p::inject_mouse_move(0, static_cast<float>(i), static_cast<float>(i + 1));
        p::inject_scroll(0, 1.0f, -1.0f);
        p::inject_text(0, "x");
        p::inject_touch(0, down ? p::TouchPhase::Began : p::TouchPhase::Ended, 7, 10.0f, 20.0f);
        p::Event native;
        native.type = down ? p::EventType::KeyDown : p::EventType::KeyUp;
        native.native_key = 1015;
        p::backend::queue_event(native);
        p::GamepadState gs;
        gs.connected = true;
        gs.buttons[static_cast<int>(p::GamepadButton::A)] = down;
        (void)p::inject_gamepad_state(pad, gs);
        (void)p::poll_events(events);
        if (i == 0) first = reads.load(std::memory_order_relaxed);
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    (void)jage::test::hang_guard("platform.input the injections until the reader read among them", static_cast<double>(p::monotonic_ns() - began) / 1e9, 60, "s");
    JAGE_CHECK(reads.load() > first);
    p::remove_virtual_gamepad(pad);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, concurrent_snapshot_reads_never_tear_across_frames) {
    static_assert((static_cast<int>(p::Key::A) >> 6) == 0 && (static_cast<int>(p::Key::Menu) >> 6) == 1);
    p::reset_injected_input();
    std::vector<p::Event> events;
    p::inject_key(0, p::Key::A, true);
    p::inject_scroll(0, 1.0f, 1.0f);
    (void)p::poll_events(events);
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> key_tears{0};
    std::atomic<std::uint64_t> scroll_tears{0};
    jage::test::Thread reader([&] {
        while (!stop.load(std::memory_order_acquire)) {
            if (!p::any_key_down()) key_tears.fetch_add(1, std::memory_order_relaxed);
            float sx = 0, sy = 0;
            p::frame_scroll(sx, sy);
            if (sx != sy) scroll_tears.fetch_add(1, std::memory_order_relaxed);
            reads.fetch_add(1, std::memory_order_relaxed);
        }
    });
    JAGE_CHECK(reads_pass(reads, 0, "platform.input the snapshot reader's first read"));
    std::uint64_t first = 0;
    const std::int64_t began = p::monotonic_ns();
    for (int i = 0; injecting(i, 4000, reads, first, began); ++i) {
        const bool even = (i & 1) == 0;
        p::inject_key(0, p::Key::A, !even);
        p::inject_key(0, p::Key::Menu, even);
        const float s = even ? -1.0f : 1.0f;
        p::inject_scroll(0, s, s);
        (void)p::poll_events(events);
        if (i == 0) first = reads.load(std::memory_order_relaxed);
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    std::printf("    reads %llu, key tears %llu, scroll tears %llu\n",
        static_cast<unsigned long long>(reads.load()),
        static_cast<unsigned long long>(key_tears.load()),
        static_cast<unsigned long long>(scroll_tears.load()));
    (void)jage::test::hang_guard("platform.input the snapshot writes until the reader read among them", static_cast<double>(p::monotonic_ns() - began) / 1e9, 60, "s");
    JAGE_CHECK(reads.load() > first && key_tears.load() == 0 && scroll_tears.load() == 0);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, off_thread_gamepad_and_frame_text_emit_error_once_and_return_safely) {
    p::reset_injected_input();
    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad != p::kNoGamepad);
    p::inject_text(0, "ok");
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(pad).connected && p::frame_text() == "ok");
    struct Cap {
        std::mutex mu;
        std::vector<std::string> errors;
    } cap;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "platform") {
            auto* c = static_cast<Cap*>(user);
            std::lock_guard lk(c->mu);
            c->errors.emplace_back(d.message);
        }
    };
    jage::core::set_diagnostic_listener(on_diag, &cap, nullptr);
    bool pad1 = true, pad2 = true;
    std::string t1 = "x", t2 = "x";
    jage::test::Thread worker([&] {
        pad1 = p::gamepad(pad).connected;
        pad2 = p::gamepad(pad).connected;
        t1 = std::string(p::frame_text());
        t2 = std::string(p::frame_text());
    });
    worker.join();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    std::size_t pad_errs = 0, text_errs = 0;
    for (const std::string& m : cap.errors) {
        if (m.find("gamepad()") != std::string::npos) ++pad_errs;
        if (m.find("frame_text()") != std::string::npos) ++text_errs;
    }
    JAGE_CHECK(!pad1 && !pad2 && t1.empty() && t2.empty());
    JAGE_CHECK(pad_errs == 1 && text_errs == 1);
    p::remove_virtual_gamepad(pad);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(dialog, scripted_answers_and_the_windowless_fallbacks) {
    p::clear_dialog_answers();
    p::DialogAnswer open;
    open.paths = {"/data/a.png", "/data/b.png"};
    p::queue_dialog_answer(open);
    p::FileDialogDesc desc;
    desc.title = "Open";
    desc.multiple = true;
    std::vector<std::string> files;
    JAGE_CHECK(p::open_file_dialog(desc, files) && files.size() == 2 && files[1] == "/data/b.png" && !p::last_dialog().shown && p::last_dialog().kind == "open");
    p::queue_dialog_answer(open);
    desc.multiple = false;
    JAGE_CHECK(p::open_file_dialog(desc, files) && files.size() == 1);
    p::DialogAnswer cancelled;
    cancelled.accepted = false;
    p::queue_dialog_answer(cancelled);
    JAGE_CHECK(!p::open_file_dialog(desc, files) && files.empty());
    p::DialogAnswer save;
    save.paths = {"/data/out.json"};
    p::queue_dialog_answer(save);
    p::queue_dialog_answer(save);
    std::string path;
    JAGE_CHECK(p::save_file_dialog(desc, path) && path == "/data/out.json" && p::pick_folder_dialog(desc, path) && p::last_dialog().kind == "folder");
    p::DialogAnswer yes;
    yes.result = p::MessageResult::Yes;
    p::queue_dialog_answer(yes);
    p::MessageBoxDesc box;
    box.title = "Delete";
    box.text = "Delete the file?";
    box.buttons = p::MessageButtons::YesNo;
    JAGE_CHECK(p::message_box(box) == p::MessageResult::Yes && p::last_dialog().text == "Delete the file?" && p::dialog_answers_pending() == 0);
    // Return answers the first button, with safe_default the button that closing the box answers
    JAGE_CHECK(p::last_dialog().default_answer == p::MessageResult::Yes);
    box.safe_default = true;
    p::queue_dialog_answer(yes);
    JAGE_CHECK(p::message_box(box) == p::MessageResult::Yes && p::last_dialog().default_answer == p::MessageResult::No);
    for (const p::MessageButtons b : {p::MessageButtons::Ok, p::MessageButtons::OkCancel, p::MessageButtons::YesNo, p::MessageButtons::YesNoCancel, p::MessageButtons::RetryCancel,
                                      p::MessageButtons::SaveChanges, p::MessageButtons::Recover, p::MessageButtons::Reload}) {
        const p::MessageBoxDesc first{"", "", p::MessageKind::Question, b, 0}, safe{"", "", p::MessageKind::Question, b, 0, true};
        JAGE_CHECK(p::default_answer(safe) == p::safe_answer(b) && (p::default_answer(first) != p::safe_answer(b)) == (b != p::MessageButtons::Ok));
    }
    // the names a question may use for its buttons are the ones the box shows
    const auto named = [](p::MessageButtons b, std::string_view y, std::string_view n, std::string_view c) { const p::ButtonNames names = p::button_names(b); return names.yes == y && names.no == n && names.cancel == c; };
    JAGE_CHECK(named(p::MessageButtons::SaveChanges, "Save", "Don't Save", "Cancel") && named(p::MessageButtons::Recover, "Recover", "Discard", "Later"));
    JAGE_CHECK(named(p::MessageButtons::Reload, "Reload", "Keep Mine", "Cancel") && named(p::MessageButtons::ProjectPin, p::kProjectPinUpdate, p::kProjectPinOpen, "Cancel"));
    JAGE_CHECK(p::button_names(p::MessageButtons::YesNoCancel).yes.empty());

    // in batch mode nothing opens and the answer is the safe one
    p::set_batch_mode(true);
    JAGE_CHECK(!p::open_file_dialog(desc, files) && !p::save_file_dialog(desc, path) && !p::pick_folder_dialog(desc, path));
    JAGE_CHECK(p::message_box(box) == p::MessageResult::No);
    box.buttons = p::MessageButtons::YesNoCancel;
    JAGE_CHECK(p::message_box(box) == p::MessageResult::Cancel);
    box.buttons = p::MessageButtons::Ok;
    JAGE_CHECK(p::message_box(box) == p::MessageResult::Ok && !p::last_dialog().shown);
    JAGE_CHECK(!p::fatal_message_box("Fatal", "The content pack does not match this version (SF-CT-3)") && p::last_dialog().kind == "fatal" && p::last_dialog().title == "Fatal");
    p::queue_dialog_answer(yes);
    JAGE_CHECK(p::fatal_message_box("Fatal", "scripted") && !p::last_dialog().shown);
    p::WindowDesc window;
    JAGE_CHECK(p::create_window(window) == 0);  // no window either, whether a display exists or not
    p::set_batch_mode(false);
#if defined(__APPLE__)
    // Cocoa dialogs need the main thread: another thread gets "unavailable" while the main thread waits in join, no hang
    bool opened = true, shown = true;
    p::MessageResult answer = p::MessageResult::Yes;
    jage::test::Thread off_main([&] {
        opened = p::open_file_dialog(desc, files);
        answer = p::message_box(box);
        shown = p::last_dialog().shown;
    });
    off_main.join();
    JAGE_CHECK(!opened && answer == p::MessageResult::Ok && !shown);
#endif
}

#if defined(_WIN32)
// Bug: a request to end only counted while a box was open, and nobody read the count.
JAGE_TEST(dialog, a_request_to_end_closes_an_open_box) {
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::clear_dialog_answers();
    for (const bool fatal : {false, true}) {
        std::thread ender([] { p::sleep_ns(2'000'000'000); p::request_termination(); });
        p::MessageBoxDesc box;
        box.title = "jage test box";
        box.buttons = p::MessageButtons::OkCancel;
        JAGE_CHECK(fatal ? p::fatal_message_box("jage test box", "It closes by itself.") : p::message_box(box) == p::MessageResult::Cancel);
        JAGE_CHECK(p::last_dialog().shown);
        ender.join();
    }
    p::shutdown();
}

// Bug: a file chooser opened without a parent had no owner, and a click beside it put it behind the program's window.
JAGE_TEST(dialog, without_a_parent_the_active_window_owns_it_and_the_others_take_no_click) {
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::clear_dialog_answers();
    p::WindowDesc wd;
    wd.width = 320;
    wd.height = 200;
    const p::WindowId ids[2] = {p::create_window(wd), p::create_window(wd)};
    JAGE_CHECK(ids[0] != 0 && ids[1] != 0);
    const HWND windows[2] = {static_cast<HWND>(p::native_surface(ids[0]).layer_or_hwnd), static_cast<HWND>(p::native_surface(ids[1]).layer_or_hwnd)};
    for (const bool chooser : {false, true}) {
        for (const int active : {0, 1}) {
            (void)::SetActiveWindow(windows[active]);
            HWND owner = nullptr;
            bool other_enabled = true;
            std::thread reader([&] {
                HWND box = nullptr;
                for (int i = 0; i < 200 && box == nullptr; ++i) {
                    p::sleep_ns(50'000'000);
                    box = ::FindWindowW(L"#32770", L"jage owner test");
                }
                if (box == nullptr) return;
                p::sleep_ns(500'000'000);
                owner = ::GetWindow(box, GW_OWNER);
                other_enabled = ::IsWindowEnabled(windows[1 - active]) != FALSE;
                (void)::PostMessageW(box, WM_COMMAND, IDCANCEL, 0);
            });
            if (chooser) {
                p::FileDialogDesc desc;
                desc.title = "jage owner test";
                std::string folder;
                JAGE_CHECK(!p::pick_folder_dialog(desc, folder));
            } else {
                p::MessageBoxDesc box;
                box.title = "jage owner test";
                box.buttons = p::MessageButtons::OkCancel;
                JAGE_CHECK(p::message_box(box) == p::MessageResult::Cancel);
            }
            reader.join();
            JAGE_CHECK(owner == windows[active] && !other_enabled);
            JAGE_CHECK(::IsWindowEnabled(windows[0]) != FALSE && ::IsWindowEnabled(windows[1]) != FALSE);
        }
    }
    p::destroy_window(ids[1]);
    p::destroy_window(ids[0]);
    p::shutdown();
}

// Bug: a question that explained Reload and Keep Mine came with the buttons Yes and No.
JAGE_TEST(dialog, named_buttons_carry_their_names_and_escape_stays_the_safe_answer) {
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::clear_dialog_answers();
    for (const p::MessageButtons kind : {p::MessageButtons::SaveChanges, p::MessageButtons::Recover, p::MessageButtons::Reload, p::MessageButtons::YesNoCancel}) {
        std::wstring shown[3];
        std::thread reader([&] {
            HWND box = nullptr;
            for (int i = 0; i < 200 && box == nullptr; ++i) {
                p::sleep_ns(50'000'000);
                box = ::FindWindowW(L"#32770", L"jage names test");
            }
            if (box == nullptr) return;
            p::sleep_ns(500'000'000);
            const int ids[3] = {IDYES, IDNO, IDCANCEL};
            for (int i = 0; i < 3; ++i) {
                wchar_t text[64] = {};
                (void)::GetDlgItemTextW(box, ids[i], text, 64);
                shown[i] = text;
            }
            (void)::PostMessageW(box, WM_KEYDOWN, VK_ESCAPE, 0);
        });
        p::MessageBoxDesc box;
        box.title = "jage names test";
        box.buttons = kind;
        JAGE_CHECK(p::message_box(box) == p::MessageResult::Cancel);
        reader.join();
        const p::ButtonNames names = p::button_names(kind);
        const auto is = [](const std::wstring& text, std::string_view name) { return text == std::wstring(name.begin(), name.end()); };
        // after a named box a plain one has the system's own names again
        if (names.yes.empty()) JAGE_CHECK(!shown[0].empty() && !is(shown[0], "Reload"));
        else JAGE_CHECK(is(shown[0], names.yes) && is(shown[1], names.no) && is(shown[2], names.cancel));
    }
    p::shutdown();
}
#endif

JAGE_TEST(haptics, rumble_without_a_device_is_safe_and_reported_by_capability) {
    p::set_gamepad_rumble(0, 1.0f, 1.0f);
    p::set_gamepad_rumble(0, 0.0f, 0.0f);
    p::set_gamepad_rumble(99, 1.0f, 1.0f);
    const std::uint32_t pad = p::add_virtual_gamepad();
    JAGE_CHECK(pad != p::kNoGamepad);
    p::set_gamepad_rumble(pad, 0.5f, 0.25f);
    p::set_gamepad_rumble(pad, 0.0f, 0.0f);
    p::remove_virtual_gamepad(pad);
    const auto haptics = p::capability(p::Capability::Haptics);
    JAGE_CHECK(!haptics.backend.empty() && (haptics.available || !haptics.reason.empty()));
#if defined(_WIN32)
    JAGE_CHECK(haptics.available && haptics.backend == "xinput");
#elif defined(__APPLE__)
    JAGE_CHECK(haptics.backend == "corehaptics");
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(JAGE_PROFILE_server)
    if (!jage::core::platform_descriptor::kExternal) JAGE_CHECK(haptics.backend == "evdev-ff");
#endif
    p::reset_injected_input();
}

JAGE_TEST(application, paths_batch_mode_frame_pacing_and_startup_time) {
    JAGE_CHECK(p::data_path() == p::executable_directory());
    p::set_data_path("C:\\project\\game/");
    JAGE_CHECK(p::data_path() == "C:/project/game");
    // build.loose data follows the data path until a built player names its build folder
    JAGE_CHECK(p::loose_data_path() == "C:/project/game");
    p::set_loose_data_path("C:\\builds\\game/");
    JAGE_CHECK(p::loose_data_path() == "C:/builds/game" && p::data_path() == "C:/project/game");
    p::set_loose_data_path("");
    p::set_data_path("");
    JAGE_CHECK(p::loose_data_path() == p::executable_directory());
    p::set_application_name("jage-platform-test");
    JAGE_CHECK(p::persistent_data_path() == p::role_folder_in(p::user_data_directory("jage-platform-test")) && p::temporary_cache_path() == p::role_folder_in(p::user_cache_directory("jage-platform-test")));
    (void)p::remove_directory(p::persistent_data_path());
    (void)p::remove_directory(p::temporary_cache_path());
    p::set_batch_mode(true);
    JAGE_CHECK(p::batch_mode());
    p::set_batch_mode(false);
    JAGE_CHECK(!p::batch_mode());
    p::set_vsync_count(9);
    JAGE_CHECK(p::vsync_count() == 4);
    p::set_vsync_count(-3);
    JAGE_CHECK(p::vsync_count() == 0);
    p::set_target_frame_rate(100);
    JAGE_CHECK(p::target_frame_rate() == 100);
    // 20 frames at 100 Hz take 200 ms; with vsync on the target is ignored
    jage::test::timing_bound("platform.app 20 frames paced at 100 Hz", jage::test::Bound::Below, 5000, "ms", [&] {
        const std::int64_t begin = p::monotonic_ns();
        for (int i = 0; i < 20; ++i) (void)p::pace_frame(p::monotonic_ns());
        const std::int64_t paced = p::monotonic_ns() - begin;
        JAGE_CHECK(paced >= 195'000'000);
        return static_cast<double>(paced) / 1e6;
    });
    p::set_vsync_count(1);
    jage::test::timing_bound("platform.app 20 frames with vsync on", jage::test::Bound::Below, 1000, "ms", [&] {
        const std::int64_t begin = p::monotonic_ns();
        for (int i = 0; i < 20; ++i) JAGE_CHECK(p::pace_frame(p::monotonic_ns()) == 0);
        return static_cast<double>(p::monotonic_ns() - begin) / 1e6;
    });
    p::set_target_frame_rate(-1);
    JAGE_CHECK(p::target_frame_rate() == -1);
    JAGE_CHECK(p::realtime_since_startup_ns() > 0 && p::realtime_since_startup_ns() <= p::monotonic_ns());
}

// A listener runs at each change of the suspension and not on a repeat; the resume count moves at each end of one.
#if defined(__APPLE__)
namespace {
// Whether this process holds an assertion against idle display sleep, as pmset -g assertions lists it.
bool holds_display_assertion() {
    CFDictionaryRef by_pid = nullptr;
    if (IOPMCopyAssertionsByProcess(&by_pid) != kIOReturnSuccess || by_pid == nullptr) return false;
    const int pid = getpid();
    CFNumberRef key = CFNumberCreate(nullptr, kCFNumberIntType, &pid);
    const auto list = static_cast<CFArrayRef>(CFDictionaryGetValue(by_pid, key));
    bool found = false;
    for (CFIndex i = 0; list != nullptr && i < CFArrayGetCount(list); ++i) {
        const auto assertion = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
        const auto type = static_cast<CFStringRef>(CFDictionaryGetValue(assertion, kIOPMAssertionTypeKey));
        found = found || (type != nullptr && CFStringCompare(type, kIOPMAssertionTypePreventUserIdleDisplaySleep, 0) == kCFCompareEqualTo);
    }
    CFRelease(key);
    CFRelease(by_pid);
    return found;
}
}  // namespace
#endif

// The processor's name keys the per-machine timing budgets: never empty on a desktop platform, where a /proc file reports a size of 0.
JAGE_TEST(application, the_processor_has_a_name) {
    const std::string name = p::processor_name();
    std::printf("    processor: %s\n", name.c_str());
#if defined(__APPLE__) || defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    JAGE_CHECK(!name.empty());
#endif
}

// Acceptance: keep_screen_on switches the platform's own hold on the display and back; macOS shows it as a process assertion.
JAGE_TEST(application, keep_screen_on_holds_the_display_and_lets_it_go) {
#if defined(_WIN32)
    // Windows grants a display request in a user's session and refuses it in session 0 (services, ssh)
    DWORD session = 0;
    JAGE_CHECK(ProcessIdToSessionId(GetCurrentProcessId(), &session) != 0);
    JAGE_CHECK(jage::platform::keep_screen_on_supported() == (session != 0));
#endif
    JAGE_CHECK(!jage::platform::keep_screen_on());
    const bool applied = jage::platform::set_keep_screen_on(true);
    JAGE_CHECK(jage::platform::keep_screen_on() && applied == jage::platform::keep_screen_on_supported());
#if defined(__APPLE__)
    JAGE_CHECK(holds_display_assertion());
#endif
    JAGE_CHECK(jage::platform::set_keep_screen_on(false) == jage::platform::keep_screen_on_supported());
    JAGE_CHECK(!jage::platform::keep_screen_on());
#if defined(__APPLE__)
    JAGE_CHECK(!holds_display_assertion());
#endif
}

JAGE_TEST(application, suspend_listeners_run_at_each_change) {
    std::vector<bool> seen;
    const std::uint64_t resumes = p::application_resumes();
    p::backend::set_application_suspended(false);
    p::set_suspend_listener(&seen, [](bool suspended, void* user) { static_cast<std::vector<bool>*>(user)->push_back(suspended); }, &seen);
    p::backend::set_application_suspended(true);
    p::backend::set_application_suspended(true);
    JAGE_CHECK(p::application_suspended() && p::application_resumes() == resumes);
    p::backend::set_application_suspended(false);
    JAGE_CHECK(!p::application_suspended() && p::application_resumes() == resumes + 1);
    p::set_suspend_listener(&seen, nullptr, nullptr);
    p::backend::set_application_suspended(true);
    p::backend::set_application_suspended(false);
    JAGE_CHECK((seen == std::vector<bool>{true, false}) && p::application_resumes() == resumes + 2);
}

// iOS in the background (manual 04, "The GPU hold"): every submission waits at the gate, the parked loop wakes for a memory warning,
// and an end in the background refuses GPU work without blocking anyone. The refusal lasts for the process, so it comes last.
JAGE_TEST(application, the_gpu_hold_stops_every_submission_until_the_app_is_back) {
    JAGE_CHECK(!p::gpu_hold_requested() && p::hold_gpu_work() == 0 && p::begin_gpu_submit());
    p::backend::request_gpu_hold(true);
    JAGE_CHECK(p::gpu_hold_requested() && !p::backend::wait_gpu_held(0.01));  // a submission is in flight
    p::end_gpu_submit();
    JAGE_CHECK(p::backend::wait_gpu_held(30.0));
    const std::uint64_t before = p::gpu_submissions();
    std::atomic<int> submitted{0};
    std::atomic<std::int64_t> held{-1};
    std::thread loader([&] { if (p::begin_gpu_submit()) { submitted.store(1); p::end_gpu_submit(); } });
    std::thread loop([&] { held.store(p::hold_gpu_work()); });
    JAGE_CHECK(p::backend::wait_gpu_hold_parked(1, 1, 30.0));
    const std::int64_t hold_t0 = p::monotonic_ns();
    while (p::monotonic_ns() - hold_t0 < 20'000'000) p::sleep_ns(1'000'000);
    JAGE_CHECK(submitted.load() == 0 && held.load() == -1 && p::gpu_submissions() == before);
    p::backend::wake_gpu_hold();  // a memory warning: the loop runs its handlers and parks again
    loop.join();
    JAGE_CHECK(held.load() >= 20'000'000 && p::gpu_hold_requested() && submitted.load() == 0);
    p::backend::request_gpu_hold(false);
    loader.join();
    std::uint64_t waited = 0, through = 9;
    p::backend::last_gpu_hold(waited, through);
    JAGE_CHECK(submitted.load() == 1 && waited == 1 && through == 0 && !p::gpu_hold_requested());
    p::backend::request_gpu_hold(true);
    std::thread late([&] { submitted.store(p::begin_gpu_submit() ? 2 : 3); });
    JAGE_CHECK(p::backend::wait_gpu_hold_parked(0, 1, 30.0));
    p::backend::refuse_gpu_work();  // the end in the background: the waiting submission is refused, the loop does not park
    late.join();
    JAGE_CHECK(submitted.load() == 3 && p::gpu_work_refused() && !p::gpu_hold_requested() && p::hold_gpu_work() == 0 && !p::begin_gpu_submit());
}

JAGE_TEST(write_budget, limits_cost_model_and_window) {
    JAGE_CHECK(!p::write_budget().limited() && !p::has(p::Capability::WriteLimits));
    p::WriteBudget budget;
    budget.max_writes_per_minute = 64;
    budget.max_bytes_per_minute = 32 << 20;
    budget.window_seconds = 300;
    budget.writes_per_commit = 4;
    budget.writes_per_blob = 1;
    JAGE_CHECK(budget.limited());
    JAGE_CHECK(budget.estimate_writes(0) == 4 && budget.estimate_writes(3) == 7 && p::WriteBudget{}.estimate_writes(5) == 1);
    // 64 writes a minute over five minutes: 320 in the window, 240 for automatic saves
    p::WriteMeter meter(budget);
    std::int64_t now = 1'000'000'000;
    for (int i = 0; i < 60; ++i) {
        JAGE_CHECK(meter.fits(4, 1000, now, budget.automatic_share));
        meter.record(4, 1000, now);
        now += 1'000'000'000;
    }
    JAGE_CHECK(meter.writes_in_window(now) == 240 && meter.bytes_in_window(now) == 60'000);
    JAGE_CHECK(!meter.fits(4, 0, now, budget.automatic_share) && meter.fits(4, 0, now, 1.0f));
    JAGE_CHECK(!meter.fits(1, std::uint64_t{160} << 20, now, 1.0f));
    // the first record leaves the window after five minutes
    now += 300'000'000'000LL;
    JAGE_CHECK(meter.writes_in_window(now) == 0 && meter.fits(240, 0, now, budget.automatic_share));
    // an adapter carries its own budget
    p::Adapter console{p::AdapterInfo{p::PlatformId::Unknown, "Test console", "test", "Test store", true, false, 1.0f}, [](p::Capability) { return p::CapabilityInfo{false, "test", "test"}; }, budget};
    p::register_adapter(console);
    JAGE_CHECK(p::write_budget() == budget && p::write_budget().limited());
}

JAGE_TEST(profiler, file_and_map_paths_record_zones) {
    const jage::test::TempDir dir_tmp_9("platform-zones", false);
    const std::string& dir = dir_tmp_9.path();
    JAGE_CHECK(p::create_directories(dir));
    jage::core::reset();
    const std::string f = p::join(dir, "z.bin");
    const std::vector<std::uint8_t> bytes(100, 7);
    std::vector<std::uint8_t> back;
    JAGE_CHECK(p::write_file(f, bytes) && p::read_file(f, back));
    p::MappedFile mapped;
    JAGE_CHECK(mapped.open(f));
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::list_directory(dir, entries));
    const auto capture = jage::core::capture();
    int write = 0, read = 0, map = 0, list = 0;
    for (const auto& z : capture.zones) {
        if (z.subsystem != "platform") continue;
        if (z.name == "file.write") ++write;
        if (z.name == "file.read") ++read;
        if (z.name == "file.map") ++map;
        if (z.name == "file.list") ++list;
    }
    JAGE_CHECK(write == 1 && read == 1 && map == 1 && list == 1);
    mapped.close();
    JAGE_CHECK(p::remove_directory(dir));
}

JAGE_TEST(app_icon, embedded_png_set_and_the_platform_icon_build_are_reached_headless) {
    const auto images = p::app_icon_images();
    JAGE_CHECK(images.size() == 8);
    const std::uint32_t sizes[8] = {16, 32, 48, 64, 128, 256, 512, 1024};
    for (std::size_t i = 0; i < images.size() && i < 8; ++i) {
        JAGE_CHECK(images[i].size == sizes[i] && images[i].png.size() > 8);
        JAGE_CHECK(std::memcmp(images[i].png.data(), "\x89PNG\r\n\x1a\n", 8) == 0);
        // IHDR width and height are big-endian at offsets 16 and 20
        const std::uint8_t* b = images[i].png.data();
        JAGE_CHECK(((static_cast<std::uint32_t>(b[16]) << 24) | (static_cast<std::uint32_t>(b[17]) << 16) | (static_cast<std::uint32_t>(b[18]) << 8) | b[19]) == sizes[i]);
    }
#if defined(__APPLE__)
    // macOS builds the NSImage for the dock from the embedded PNGs without a window server: one representation per PNG
    JAGE_CHECK(p::app_icon_representations() == images.size());
    // The call refuses before init(); where the run may open windows (windows_allowed) init() sets the icon.
    JAGE_CHECK(!p::apply_app_icon());
    if (jage::test::windows_allowed()) {
        JAGE_CHECK(p::init() && p::apply_app_icon());
        const auto identity = p::app_identity();
        if (identity.bundle_id.empty()) JAGE_CHECK(identity.menu_title == "JAGE");
        p::shutdown();
    }
#elif defined(_WIN32)
    JAGE_CHECK(p::app_icon_representations() == 0);  // the test executable carries no icon resource; jage.exe does (app_icon_resource)
#else
    JAGE_CHECK(p::app_icon_representations() == 0 && !p::apply_app_icon());
#endif
}

JAGE_TEST(exit, a_worker_can_wake_the_loop_during_shutdown) {
    const std::string_view args[] = {"late-worker"};
    p::ProcessResult r;
    JAGE_CHECK(jage::test::run_process(p::executable_path(), args, r));
}

// A second exit_now waits for the first caller's cleanups past two seconds, and the first caller's code ends the process.
JAGE_TEST(exit, a_second_exit_now_waits_for_the_first_callers_cleanups) {
    jage::test::TempDir dir("exit-now");
    const std::string marker = dir.child("cleaned.txt");
    const std::string_view args[] = {"exit-now", "race", marker};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r));
    std::printf("    exit_now race: exit=%d, cleanup finished=%d\n", r.exit_code, p::exists(marker) ? 1 : 0);
    JAGE_CHECK(r.exit_code == 7 && p::exists(marker));
}

// A cleanup that calls exit_now itself ends the process at once with that code instead of waiting for itself.
JAGE_TEST(exit, an_exit_now_inside_a_cleanup_ends_the_process_at_once) {
    jage::test::TempDir dir("exit-now-inner");
    const std::string marker = dir.child("cleaned.txt");
    const std::string_view args[] = {"exit-now", "inner", marker};
    p::ProcessResult r;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r));
    JAGE_CHECK(r.exit_code == 5 && !p::exists(marker));
}

std::atomic<int> g_sentinel_term{0}, g_sentinel_int{0};
void sentinel_term(int) { g_sentinel_term.fetch_add(1); }
void sentinel_int(int) { g_sentinel_int.fetch_add(1); }

// A SIGTERM or SIGINT only counts, another thread's request too, and the handlers that were there return with the last restore
JAGE_TEST(termination, signals_and_requests_from_other_threads_are_counted_not_acted_on) {
    (void)std::signal(SIGTERM, &sentinel_term);
    (void)std::signal(SIGINT, &sentinel_int);
    p::install_termination_handler();
    p::install_termination_handler();
    const std::uint32_t before = p::termination_count();
    JAGE_CHECK(std::raise(SIGTERM) == 0 && p::termination_count() == before + 1 && g_sentinel_term.load() == 0);
    std::thread other([] { p::request_termination(); });
    while (p::termination_count() != before + 2) std::this_thread::yield();
    other.join();
    p::finish_termination();
    p::restore_termination_handler();  // nested: the handler stays until the last restore
    JAGE_CHECK(std::raise(SIGTERM) == 0 && g_sentinel_term.load() == 1);  // the second signal takes the handling that was there
    p::restore_termination_handler();
    JAGE_CHECK(std::signal(SIGINT, SIG_DFL) == &sentinel_int);  // restored: the handler of the process is back
    JAGE_CHECK(std::signal(SIGTERM, SIG_DFL) == &sentinel_term);
    p::restore_termination_handler();  // a restore without an install does nothing
    // a new install starts a new tally: its first signal counts again
    p::install_termination_handler();
    const std::uint32_t again = p::termination_count();
    JAGE_CHECK(std::raise(SIGINT) == 0 && p::termination_count() == again + 1 && g_sentinel_int.load() == 0);
    p::restore_termination_handler();
}

// While a NextTerminationEnds lives the first signal takes the handling that was there; after it the first one only counts again
JAGE_TEST(termination, an_end_that_reads_no_count_gives_the_first_signal_the_saved_handling) {
    (void)std::signal(SIGTERM, &sentinel_term);
    const int handled = g_sentinel_term.load();
    p::install_termination_handler();
    { const p::NextTerminationEnds unused; }
    JAGE_CHECK(std::raise(SIGTERM) == 0 && g_sentinel_term.load() == handled);
    p::restore_termination_handler();
    p::install_termination_handler();
    {
        const p::NextTerminationEnds ends;
        JAGE_CHECK(std::raise(SIGTERM) == 0 && g_sentinel_term.load() == handled + 1);
    }
    p::restore_termination_handler();
    JAGE_CHECK(std::signal(SIGTERM, SIG_DFL) == &sentinel_term);
}

// A command's TerminationStop sets its flag at a SIGINT, so its serve loop returns and its destructors run; at its end the handler returns
JAGE_TEST(termination, a_termination_stop_sets_its_flag_at_a_signal_and_its_end_finishes_and_restores) {
    (void)std::signal(SIGINT, &sentinel_int);
    const int handled = g_sentinel_int.load();
    std::atomic<bool> stop{false};
    {
        const p::TerminationStop guard(stop);
        JAGE_CHECK(!stop.load() && !p::termination_finished());
        JAGE_CHECK(std::raise(SIGINT) == 0 && stop.load() && g_sentinel_int.load() == handled);
    }
    JAGE_CHECK(p::termination_finished());
    stop.store(false);
    p::request_termination();  // after its end a request leaves the flag alone
    JAGE_CHECK(!stop.load());
    JAGE_CHECK(std::signal(SIGINT, SIG_DFL) == &sentinel_int);
}

// A session end runs the host's handler where the window system calls it; without one a Quit event with session_end is queued
JAGE_TEST(termination, a_session_end_runs_the_handler_in_place_and_without_one_is_queued) {
    static int ran = 0;
    p::set_session_end_handler([](void* user) { ++*static_cast<int*>(user); }, &ran);
    p::announce_session_end();
    JAGE_CHECK(ran == 1);
    p::set_session_end_handler(nullptr, nullptr);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    events.clear();
    p::announce_session_end();
    (void)p::poll_events(events);
    JAGE_CHECK(ran == 1 && events.size() == 1 && events[0].type == p::EventType::Quit && events[0].session_end);
}

// macOS names why a quit Apple event was sent: a shutdown, a restart and a logout end the session, a quit does not
JAGE_TEST(termination, only_a_shutdown_a_restart_and_a_logout_end_the_session) {
    const auto code = [](const char (&c)[5]) { return (static_cast<std::uint32_t>(c[0]) << 24) | (static_cast<std::uint32_t>(c[1]) << 16) | (static_cast<std::uint32_t>(c[2]) << 8) | static_cast<std::uint32_t>(c[3]); };
    JAGE_CHECK(p::quit_reason_ends_session(code("shut")) && p::quit_reason_ends_session(code("rest")) && p::quit_reason_ends_session(code("rlgo")));
    JAGE_CHECK(!p::quit_reason_ends_session(code("quia")) && !p::quit_reason_ends_session(0));
    JAGE_CHECK(!p::refuse_quit());
}

#if !defined(_WIN32)
namespace {
void count_usr1(int) {}
// The thread sanitizer installs every action with all signals blocked, so the mask it reads back is full
#if defined(JAGE_PLATFORM_TESTS_TSAN)
constexpr bool kMaskReadsBack = false;
#else
constexpr bool kMaskReadsBack = true;
#endif
}  // namespace

// SIGUSR1 left at the default action with SA_SIGINFO (as a Go parent leaves it) goes back to flags 0 and is named; a real handler stays
JAGE_TEST(termination, an_inherited_signal_with_flags_and_no_handler_is_reset_and_a_handler_is_kept) {
    struct sigaction saved1{}, saved2{};
    JAGE_CHECK(::sigaction(SIGUSR1, nullptr, &saved1) == 0 && ::sigaction(SIGUSR2, nullptr, &saved2) == 0);
    struct sigaction leftover{};
    leftover.sa_handler = SIG_DFL;
    leftover.sa_flags = SA_SIGINFO;
    sigemptyset(&leftover.sa_mask);
    sigaddset(&leftover.sa_mask, SIGTERM);
    struct sigaction real{};
    real.sa_handler = &count_usr1;
    real.sa_flags = SA_RESTART;
    sigemptyset(&real.sa_mask);
    JAGE_CHECK(::sigaction(SIGUSR1, &leftover, nullptr) == 0 && ::sigaction(SIGUSR2, &real, nullptr) == 0);
    std::vector<std::string> lines;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) { static_cast<std::vector<std::string>*>(user)->emplace_back(d.message); }, &lines);
    JAGE_CHECK(p::reset_inherited_signal_dispositions() == 1);
    JAGE_CHECK(p::reset_inherited_signal_dispositions() == 0);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
    struct sigaction now1{}, now2{};
    JAGE_CHECK(::sigaction(SIGUSR1, nullptr, &now1) == 0 && ::sigaction(SIGUSR2, nullptr, &now2) == 0);
    JAGE_CHECK(now1.sa_handler == SIG_DFL && (now1.sa_flags & SA_SIGINFO) == 0 && (!kMaskReadsBack || sigismember(&now1.sa_mask, SIGTERM) == 0));
    JAGE_CHECK(now2.sa_handler == &count_usr1 && (now2.sa_flags & SA_RESTART) != 0);
    JAGE_CHECK(lines.size() == 1 && lines[0].starts_with("SIGUSR1 came with the default action and flags 0x") && lines[0].find("reset to flags 0") != std::string::npos);
    leftover.sa_handler = SIG_IGN;
    JAGE_CHECK(::sigaction(SIGUSR1, &leftover, nullptr) == 0 && p::reset_inherited_signal_dispositions() == 1);
    JAGE_CHECK(::sigaction(SIGUSR1, nullptr, &now1) == 0 && now1.sa_handler == SIG_IGN && (now1.sa_flags & SA_SIGINFO) == 0);
    JAGE_CHECK(::sigaction(SIGUSR1, &saved1, nullptr) == 0 && ::sigaction(SIGUSR2, &saved2, nullptr) == 0);
}
#endif

JAGE_TEST(adapter, every_capability_resolves_and_scopes_parse) {
    const auto& a = p::adapter();
#if defined(__EMSCRIPTEN__)
    JAGE_CHECK(a.platform == p::PlatformId::Web && !a.name.empty() && a.backend == "web");
#else
    JAGE_CHECK(a.platform != p::PlatformId::Unknown && !a.name.empty() && a.backend == "desktop");
#endif
    for (int c = 0; c < static_cast<int>(p::Capability::Count); ++c) {
        const auto info = p::capability(static_cast<p::Capability>(c));
        JAGE_CHECK(!info.backend.empty() && (info.available || !info.reason.empty()));
        JAGE_CHECK(!p::capability_name(static_cast<p::Capability>(c)).empty());
    }
#if defined(__EMSCRIPTEN__)
    JAGE_CHECK(!p::has(p::Capability::ProcessLaunch) && !p::has(p::Capability::Store));
#else
    JAGE_CHECK(p::has(p::Capability::ProcessLaunch) && !p::has(p::Capability::Store));
#endif
#if defined(__linux__) && !defined(__ANDROID__) && !defined(JAGE_PROFILE_server)
    if (!jage::core::platform_descriptor::kExternal) {
        const auto gp = p::capability(p::Capability::Gamepad);
        JAGE_CHECK(gp.available && gp.backend == "evdev" && gp.reason.empty());
        const auto hap = p::capability(p::Capability::Haptics);
        JAGE_CHECK(hap.backend == "evdev-ff" && (hap.available || !hap.reason.empty()));
    }
#endif
    JAGE_CHECK(p::parse_scope("all") == p::kAllPlatforms && p::parse_scope("") == p::kAllPlatforms);
    const auto m = p::parse_scope("windows, macos,external,,a-console");
    JAGE_CHECK(m == (p::platform_bit(p::PlatformId::Windows) | p::platform_bit(p::PlatformId::MacOS) | p::platform_bit(p::PlatformId::External)));
    JAGE_CHECK(p::scope_text(m) == "macos,windows,external" && p::platform_name(p::PlatformId::External) == "external");
#if defined(__EMSCRIPTEN__)
    JAGE_CHECK(p::in_scope(p::kAllPlatforms) && p::in_scope(p::platform_bit(p::PlatformId::Web)) && !p::in_scope(p::platform_bit(p::PlatformId::Windows)));
#else
    JAGE_CHECK(p::in_scope(p::kAllPlatforms) && !p::in_scope(p::platform_bit(p::PlatformId::Web)));
#endif
    // a scope of no platform this build names stays no platform through its text, never all of them
    const auto unknown = p::parse_scope("a-console");
    JAGE_CHECK(unknown == 0 && p::scope_text(unknown) == "none" && p::parse_scope(p::scope_text(unknown)) == 0 && p::parse_scope("none") == 0);
    JAGE_CHECK(p::scope_text(static_cast<p::PlatformMask>(1u << 7)) == "none" && !p::in_scope(p::parse_scope("none")));
}

#if defined(_WIN32)
JAGE_TEST(app_icon_resource, jage_exe_carries_icon_resource_1) {
    // jage.exe links icon/jage.rc: group icon 1 with six PNG frames. Open the executable as data, as Explorer does.
    std::string exe;
    if (!p::get_env("JAGE_EXE", exe)) exe = p::normalize(p::join(p::executable_directory(), "../../../cli/jage.exe"));
    const std::wstring wide = [&] {
        const int n = ::MultiByteToWideChar(CP_UTF8, 0, exe.data(), static_cast<int>(exe.size()), nullptr, 0);
        std::wstring w(static_cast<std::size_t>(n), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, exe.data(), static_cast<int>(exe.size()), w.data(), n);
        return w;
    }();
    HMODULE module = ::LoadLibraryExW(wide.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    JAGE_CHECK(module != nullptr);
    if (module == nullptr) return;
    // RT_GROUP_ICON follows the UNICODE define (JAGE does not set it): name the wide resource type explicitly
    JAGE_CHECK(::FindResourceW(module, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(14)) != nullptr);  // 14 = RT_GROUP_ICON
    for (const int size : {16, 32, 48, 256}) {
        HANDLE icon = ::LoadImageW(module, MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
        JAGE_CHECK(icon != nullptr);
        if (icon != nullptr) ::DestroyIcon(static_cast<HICON>(icon));
    }
    ::FreeLibrary(module);
}
#endif

JAGE_TEST(input, keys_that_print_nothing_have_their_own_labels_on_macos) {
#if defined(__APPLE__) && TARGET_OS_OSX
    JAGE_CHECK(p::key_label(p::Key::Escape) == "Esc");
    JAGE_CHECK(p::key_label(p::Key::Enter) == "Return" && p::key_label(p::Key::KpEnter) == "Num Enter");
    JAGE_CHECK(p::key_label(p::Key::LeftAlt) == "Left Option" && p::key_label(p::Key::RightAlt) == "Right Option");
    JAGE_CHECK(p::key_label(p::Key::LeftSuper) == "Left Command" && p::key_label(p::Key::RightSuper) == "Right Command");
    JAGE_CHECK(p::key_label(p::Key::LeftShift) == "Left Shift");
    JAGE_CHECK(p::key_label(p::Key::Backspace) == "Backspace" && p::key_label(p::Key::Delete) == "Delete");
    JAGE_CHECK(p::key_label(p::Key::Up) == "Up Arrow" && p::key_label(p::Key::Left) == "Left Arrow");
    JAGE_CHECK(p::key_label(p::Key::Down) == "Down Arrow" && p::key_label(p::Key::Right) == "Right Arrow");
    JAGE_CHECK(p::key_label(p::Key::Pause) == "Pause");
    JAGE_CHECK(p::key_label(p::Key::KpDecimal) == "Num .");
    JAGE_CHECK(p::key_label(p::Key::KpMultiply) == "Num *" && p::key_label(p::Key::KpAdd) == "Num +" && p::key_label(p::Key::KpSubtract) == "Num -");
    JAGE_CHECK(p::backend::macos_use_keyboard_layout("com.apple.keylayout.US"));
    JAGE_CHECK(p::key_label(p::Key::D7) == "7" && p::key_label(p::Key::Kp7) == "Num 7");
    JAGE_CHECK(p::backend::macos_use_keyboard_layout(""));
    std::vector<p::Event> events;
    (void)p::poll_events(events);
#endif
    JAGE_CHECK(p::backend::english_key_label(p::Key::Escape) == "Escape" && p::backend::english_key_label(p::Key::Up) == "Up Arrow");
    JAGE_CHECK(p::backend::english_key_label(p::Key::Enter) == "Enter");
    JAGE_CHECK(p::backend::english_key_label(p::Key::LeftAlt) == "Left Alt" && p::backend::english_key_label(p::Key::RightSuper) == "Right System");
}

JAGE_TEST(input, secure_text_input_balances_to_zero_across_blur_deactivation_and_suspend) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    std::uint64_t e0 = 0, d0 = 0, e1 = 0, d1 = 0;
    p::secure_text_input_counts(e0, d0);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0));
#if defined(__APPLE__)
    JAGE_CHECK(!p::backend::macos_secure_event_input_held());
#endif
    // repeated enables are idempotent: one native enable, balance 1
    p::set_secure_text_input(0, true);
    p::set_secure_text_input(0, true);
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 1 && p::secure_text_input_active(0));
    JAGE_CHECK(e1 == e0 + 1 && d1 == d0);
#if defined(__APPLE__)
    JAGE_CHECK(p::backend::macos_secure_event_input_held());
#endif
    // WindowBlur drops secure input to 0; WindowFocus restores it while still requested
    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    blur.window = 0;
    p::backend::queue_event(blur);
    (void)p::poll_events(events);
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && e1 == d1);
#if defined(__APPLE__)
    JAGE_CHECK(!p::backend::macos_secure_event_input_held());
#endif
    p::Event focus;
    focus.type = p::EventType::WindowFocus;
    focus.window = 0;
    p::backend::queue_event(focus);
    (void)p::poll_events(events);
    JAGE_CHECK(p::secure_text_input_balance() == 1 && p::secure_text_input_active(0));
    // OS deactivation callbacks drop secure input immediately without waiting for poll_events
    p::backend::window_deactivated(0);
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && e1 == d1);
    p::backend::queue_event(focus);
    (void)p::poll_events(events);
    JAGE_CHECK(p::secure_text_input_balance() == 1 && p::secure_text_input_active(0));
    p::backend::application_deactivated();
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && e1 == d1);
    p::backend::queue_event(focus);
    (void)p::poll_events(events);
    JAGE_CHECK(p::secure_text_input_balance() == 1 && p::secure_text_input_active(0));
    // suspend_input drops secure input to 0; resuming restores it
    p::suspend_input(true);
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && e1 == d1);
    p::suspend_input(false);
    JAGE_CHECK(p::secure_text_input_balance() == 1 && p::secure_text_input_active(0));
    // window destruction and shutdown release paths always return balance to 0
    p::backend::release_window_secure_input(0);
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && e1 == d1);
    p::set_secure_text_input(0, true);
    p::set_secure_text_input(42, true);
    JAGE_CHECK(p::secure_text_input_balance() == 2);
    p::backend::release_all_secure_input();
    p::secure_text_input_counts(e1, d1);
    JAGE_CHECK(p::secure_text_input_balance() == 0 && !p::secure_text_input_active(0) && !p::secure_text_input_active(42) && e1 == d1);
#if defined(__APPLE__)
    JAGE_CHECK(!p::backend::macos_secure_event_input_held());
#endif
}

JAGE_TEST(input, supplementary_utf16_surrogate_pairs_deliver_one_scalar_text_event) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    // cross-platform UTF-16 decoder: mirrors WM_CHAR unit-by-unit delivery, focus-loss reset, bounds and lone surrogates
    p::backend::Utf16TextDecoder decoder;
    p::backend::queue_utf16_unit(0, decoder, 0xD83Du);
    p::backend::queue_utf16_unit(0, decoder, 0xDE00u);
    p::backend::queue_utf16_unit(0, decoder, 0xD800u);
    p::backend::queue_utf16_unit(0, decoder, 0xDC00u);  // U+10000
    p::backend::queue_utf16_unit(0, decoder, 0xDBFFu);
    p::backend::queue_utf16_unit(0, decoder, 0xDFFFu);  // U+10FFFF
    p::backend::queue_utf16_unit(0, decoder, 0xD83Du);  // pending high dropped across focus loss
    decoder.reset();
    p::backend::queue_utf16_unit(0, decoder, 0xDE00u);  // now a lone low surrogate: dropped
    p::backend::queue_utf16_unit(0, decoder, 0xD800u);  // lone high overwritten by next high
    p::backend::queue_utf16_unit(0, decoder, 0xD83Du);
    p::backend::queue_utf16_unit(0, decoder, 0xDE00u);
    p::backend::queue_utf16_unit(0, decoder, 0xD83Du);  // lone high before BMP scalar
    p::backend::queue_utf16_unit(0, decoder, 'A');
    p::backend::queue_utf16_unit(0, decoder, 0x001Fu);  // control char dropped
    p::backend::queue_utf16_unit(0, decoder, 0x007Fu);  // DEL dropped
    (void)p::poll_events(events);
    auto texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 5 && texts[0].codepoint == 0x1F600u && texts[1].codepoint == 0x10000u && texts[2].codepoint == 0x10FFFFu && texts[3].codepoint == 0x1F600u && texts[4].codepoint == 'A');
    JAGE_CHECK(p::frame_text() == "\xF0\x9F\x98\x80\xF0\x90\x80\x80\xF4\x8F\xBF\xBF\xF0\x9F\x98\x80" "A");
    // inject_text (the headless/Linux text path) delivers scalar code points and never emits a surrogate
    p::inject_text(0, "\xF0\x9F\x98\x80\xED\xA0\xBD");
    (void)p::poll_events(events);
    texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 2 && texts[0].codepoint == 0x1F600u && texts[1].codepoint == 0xFFFDu);
#if defined(__APPLE__) && TARGET_OS_OSX
    // macOS JageView keyDown: path with a single emoji and a mixed sequence containing lone surrogates and Apple private keys
    const std::uint16_t smile[] = {0xD83Du, 0xDE00u};
    p::backend::macos_deliver_key_text(0, smile);
    (void)p::poll_events(events);
    texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 1 && texts[0].codepoint == 0x1F600u);
    JAGE_CHECK(p::frame_text() == "\xF0\x9F\x98\x80");
    const std::uint16_t mixed[] = {'a', 0x00E4u, 0xD83Du, 0xDE00u, 0xD83Du, 'z', 0xDE00u, 0xF700u, 0xD83Cu, 0xDDE9u, 0xD83Cu, 0xDDEAu, 0xD83Du};
    p::backend::macos_deliver_key_text(0, mixed);
    (void)p::poll_events(events);
    texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 6 && texts[0].codepoint == 'a' && texts[1].codepoint == 0xE4u && texts[2].codepoint == 0x1F600u && texts[3].codepoint == 'z' && texts[4].codepoint == 0x1F1E9u && texts[5].codepoint == 0x1F1EAu);
    JAGE_CHECK(p::frame_text() == "a\xC3\xA4\xF0\x9F\x98\x80z\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA");
#endif
}

// After the crosshair of a screenshot macOS sends the moves to the program and the view's tracking area stays silent: a locked pointer takes them from the queue, each once.
JAGE_TEST(input, a_locked_pointer_moves_without_the_views_tracking_area_and_counts_no_move_twice) {
#if defined(__APPLE__) && TARGET_OS_OSX
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: no pointer is locked\n"); return; }
    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage locked pointer";
    d.width = 240;
    d.height = 160;
    d.visible = false;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0);
    std::vector<p::Event> events;
    const auto moved = [&](float dx, float dy, bool tracked) {
        (void)p::poll_events(events);
        p::backend::macos_post_move(w, dx, dy, tracked);
        (void)p::poll_events(events);
        return of_type(events, p::EventType::MouseMove, w);
    };
    p::set_cursor_mode(w, p::CursorMode::Locked);
    JAGE_CHECK(p::cursor_captured(w));
    JAGE_CHECK(moved(90, 90, false).empty());  // the first one can hold the way of a warp
    for (const bool tracked : {false, true, false}) {
        const std::vector<p::Event> moves = moved(7, -3, tracked);
        JAGE_CHECK(moves.size() == 1 && moves[0].x == 7 && moves[0].y == -3);
    }
    p::set_cursor_mode(w, p::CursorMode::None);
    JAGE_CHECK(!p::cursor_captured(w) && moved(7, -3, false).empty());  // a free pointer moves where the tracking area says
    p::destroy_window(w);
    p::shutdown();
#endif
}

// macOS sends a change of the modifiers with key code 0 after a screenshot shortcut, and 0 is the A key: no letter may go down by it.
JAGE_TEST(input, a_change_of_modifiers_presses_no_key_that_is_no_modifier) {
#if defined(__APPLE__) && TARGET_OS_OSX
    std::vector<p::Event> events;
    for (const bool suspended : {true, false}) {  // a key another test left down goes up
        p::suspend_input(suspended);
        (void)p::poll_events(events);
    }
    const auto downs = [&](std::uint16_t code, const p::Modifiers& held) {
        p::backend::macos_deliver_flags(0, code, held);
        (void)p::poll_events(events);
        return of_type(events, p::EventType::KeyDown, 0).size();
    };
    const p::Modifiers none{}, shift{true, false, false, false}, command{false, false, false, true};
    struct Letter { std::uint16_t code; p::Key key; };
    for (const Letter& letter : {Letter{0x00, p::Key::A}, Letter{0x0D, p::Key::W}, Letter{0x02, p::Key::D}}) {
        for (const p::Modifiers& held : {none, shift, command}) JAGE_CHECK(downs(letter.code, held) == 0);
        JAGE_CHECK(!p::key_down(letter.key));
    }
    // a real modifier still goes down and up, also with such an event between the two
    JAGE_CHECK(downs(0x38, shift) == 1 && p::key_down(p::Key::LeftShift));
    JAGE_CHECK(downs(0x00, shift) == 0 && !p::key_down(p::Key::A));
    JAGE_CHECK(downs(0x38, none) == 0 && !p::key_down(p::Key::LeftShift));
#endif
}

// A key's place never moves; the key a shortcut goes by is the one the layout prints there, and a layout without Latin letters leaves it on its place.
JAGE_TEST(input, a_key_event_carries_its_place_and_the_key_a_shortcut_goes_by) {
    std::vector<p::Event> events;
#if defined(__APPLE__) && TARGET_OS_OSX
    const auto press = [&](std::uint16_t code) {
        (void)p::poll_events(events);
        p::backend::macos_deliver_key(0, code, p::Modifiers{false, false, false, true}, true);
        p::backend::macos_deliver_key(0, code, p::Modifiers{false, false, false, true}, false);
        (void)p::poll_events(events);
        const std::vector<p::Event> downs = of_type(events, p::EventType::KeyDown, 0), ups = of_type(events, p::EventType::KeyUp, 0);
        JAGE_CHECK(downs.size() == 1 && ups.size() == 1 && ups[0].key == downs[0].key && ups[0].printed == downs[0].printed);
        return downs.empty() ? p::Event{} : downs[0];
    };
    struct Case { const char* layout; std::uint16_t code; p::Key place, printed; };
    const Case cases[] = {
        {"com.apple.keylayout.US", 0x10, p::Key::Y, p::Key::Y}, {"com.apple.keylayout.US", 0x21, p::Key::LeftBracket, p::Key::LeftBracket},
        {"com.apple.keylayout.German", 0x10, p::Key::Y, p::Key::Z}, {"com.apple.keylayout.German", 0x06, p::Key::Z, p::Key::Y},
        {"com.apple.keylayout.German", 0x0D, p::Key::W, p::Key::W}, {"com.apple.keylayout.German", 0x21, p::Key::LeftBracket, p::Key::LeftBracket},
        {"com.apple.keylayout.French", 0x0C, p::Key::Q, p::Key::A}, {"com.apple.keylayout.French", 0x0D, p::Key::W, p::Key::Z},
        {"com.apple.keylayout.French", 0x29, p::Key::Semicolon, p::Key::M}, {"com.apple.keylayout.French", 0x2E, p::Key::M, p::Key::Comma},
        {"com.apple.keylayout.French", 0x15, p::Key::D4, p::Key::D4}, {"com.apple.keylayout.Russian", 0x06, p::Key::Z, p::Key::Z},
        {"com.apple.keylayout.Greek", 0x0C, p::Key::Q, p::Key::Q}};
    for (const Case& c : cases) {
        JAGE_CHECK(p::backend::macos_use_keyboard_layout(c.layout));
        const p::Event e = press(c.code);
        const bool ok = e.key == c.place && e.printed == c.printed && p::shortcut_key(e) == c.printed;
        if (!ok) std::printf("    %s code 0x%02X: place %d, printed %d, wanted %d and %d\n", c.layout, c.code, static_cast<int>(e.key), static_cast<int>(e.printed), static_cast<int>(c.place), static_cast<int>(c.printed));
        JAGE_CHECK(ok);
    }
    JAGE_CHECK(p::backend::macos_use_keyboard_layout("com.apple.keylayout.German") && p::shortcut_key_label(p::Key::Z) == "Z" && p::shortcut_key_label(p::Key::LeftBracket) == "\xC3\x9C");
    JAGE_CHECK(p::backend::macos_use_keyboard_layout("com.apple.keylayout.US") && p::shortcut_key_label(p::Key::LeftBracket) == "[");
    JAGE_CHECK(!p::backend::macos_use_keyboard_layout("com.apple.keylayout.none") && p::backend::macos_use_keyboard_layout(""));
    (void)p::poll_events(events);
#elif defined(_WIN32)
    const HKL before = ::GetKeyboardLayout(0);
    std::vector<HKL> loaded(static_cast<std::size_t>(::GetKeyboardLayoutList(0, nullptr)));
    (void)::GetKeyboardLayoutList(static_cast<int>(loaded.size()), loaded.data());
    // a session without a desktop loads no layout, but German may be the active one already
    wchar_t name[KL_NAMELENGTH] = L"";
    const bool named = ::GetKeyboardLayoutNameW(name) != 0, active = named && std::wstring_view(name) == L"00000407";
    const HKL german = active ? before : ::LoadKeyboardLayoutW(L"00000407", KLF_NOTELLSHELL);
    if (german == nullptr || (!active && ::ActivateKeyboardLayout(german, 0) == nullptr)) {
        std::printf("    checked nothing: the active layout is '%ls', not 00000407, and %s 00000407 failed with error %lu\n", named ? name : L"unknown", german == nullptr ? "LoadKeyboardLayoutW" : "ActivateKeyboardLayout",
                    static_cast<unsigned long>(::GetLastError()));
        return;
    }
    std::printf("    German layout: %s\n", active ? "the session's active one" : "loaded for the test");
    JAGE_CHECK(p::key_label(p::Key::Y) == "Z" && p::printed_key(p::Key::Y) == p::Key::Z && p::printed_key(p::Key::Z) == p::Key::Y);
    JAGE_CHECK(p::printed_key(p::Key::W) == p::Key::W && p::printed_key(p::Key::LeftBracket) == p::Key::LeftBracket && p::shortcut_key_label(p::Key::LeftBracket) == "\xC3\x9C");
    // the window's own message: virtual key Z with the scan code of the key right of T
    if (jage::test::windows_allowed()) {
        JAGE_CHECK(p::init());
        p::WindowDesc desc;
        desc.title = "jage key print test";
        const p::WindowId w = p::create_window(desc);
        const HWND hwnd = ::FindWindowW(L"JageWindow", L"jage key print test");
        JAGE_CHECK(w != 0 && hwnd != nullptr);
        (void)p::poll_events(events);
        (void)::SendMessageW(hwnd, WM_KEYDOWN, 'Z', (0x15 << 16) | 1);
        (void)::SendMessageW(hwnd, WM_KEYUP, 'Z', static_cast<LPARAM>(0xC0150001u));
        (void)p::poll_events(events);
        const std::vector<p::Event> downs = of_type(events, p::EventType::KeyDown, w);
        JAGE_CHECK(downs.size() == 1 && downs[0].key == p::Key::Y && downs[0].printed == p::Key::Z);
        p::destroy_window(w);
    } else std::printf("    WM_KEYDOWN not checked: it needs a window\n");
    if (!active) (void)::ActivateKeyboardLayout(before, 0);
    if (!active && std::find(loaded.begin(), loaded.end(), german) == loaded.end()) (void)::UnloadKeyboardLayout(german);
#endif
    // an injected key has no print of its own
    p::Event injected;
    injected.key = p::Key::Z;
    JAGE_CHECK(p::shortcut_key(injected) == p::Key::Z);
}

// Drives the exact WM_CHAR entry function (backend::handle_win32_char) across every platform.
JAGE_TEST(input, win32_wm_char_decoder_combines_surrogate_pairs_and_resets_on_focus_loss) {
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::backend::Utf16TextDecoder decoder;
    // pair split across two WM_CHAR messages
    p::backend::handle_win32_char(0, decoder, 0xD83Du);
    (void)p::poll_events(events);
    JAGE_CHECK(of_type(events, p::EventType::Text, 0).empty());
    p::backend::handle_win32_char(0, decoder, 0xDE00u);
    (void)p::poll_events(events);
    auto texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 1 && texts[0].codepoint == 0x1F600u && p::frame_text() == "\xF0\x9F\x98\x80");
    // lone high surrogate before a BMP character drops the lone high and keeps the BMP scalar
    p::backend::handle_win32_char(0, decoder, 0xD83Du);
    p::backend::handle_win32_char(0, decoder, 'x');
    (void)p::poll_events(events);
    texts = of_type(events, p::EventType::Text, 0);
    JAGE_CHECK(texts.size() == 1 && texts[0].codepoint == 'x' && p::frame_text() == "x");
    // focus loss (WM_KILLFOCUS) resets a pending high surrogate so a later low surrogate is dropped
    p::backend::handle_win32_char(0, decoder, 0xD83Du);
    decoder.reset();
    p::backend::handle_win32_char(0, decoder, 0xDE00u);
    p::backend::handle_win32_char(0, decoder, 0x10000u);  // out-of-range WPARAM dropped
    p::backend::handle_win32_char(0, decoder, 0x000Du);   // control char dropped
    (void)p::poll_events(events);
    JAGE_CHECK(of_type(events, p::EventType::Text, 0).empty() && p::frame_text().empty());
}

#if defined(_WIN32)
namespace {
// The system's error boxes of the last ten minutes (Application Popup events) whose text names `needle`; -1 and `error` when the log cannot be read.
int popup_events_naming(const std::wstring& needle, DWORD& error) {
    const EVT_HANDLE query = ::EvtQuery(nullptr, L"System", L"*[System[Provider[@Name='Application Popup'] and TimeCreated[timediff(@SystemTime) <= 600000]]]", EvtQueryChannelPath);
    if (query == nullptr) {
        error = ::GetLastError();
        return -1;
    }
    int found = 0;
    EVT_HANDLE events[16];
    DWORD returned = 0;
    while (::EvtNext(query, 16, events, INFINITE, 0, &returned)) {
        for (DWORD i = 0; i < returned; ++i) {
            DWORD used = 0, properties = 0;
            (void)::EvtRender(nullptr, events[i], EvtRenderEventXml, 0, nullptr, &used, &properties);
            std::wstring xml(used / sizeof(wchar_t) + 1, L'\0');
            if (::EvtRender(nullptr, events[i], EvtRenderEventXml, static_cast<DWORD>(xml.size() * sizeof(wchar_t)), xml.data(), &used, &properties) &&
                xml.find(needle) != std::wstring::npos)
                ++found;
            (void)::EvtClose(events[i]);
        }
    }
    const DWORD ended = ::GetLastError();
    (void)::EvtClose(query);
    if (ended != ERROR_NO_MORE_ITEMS) {
        error = ended;
        return -1;
    }
    return found;
}
}  // namespace

// Library::open keeps the system's boxes off by itself, also in a process whose host never turned them off
JAGE_TEST(library, a_file_that_is_no_image_fails_with_the_systems_reason_and_no_error_box) {
    constexpr UINT kQuiet = SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX;
    const UINT process_mode = ::GetErrorMode();
    std::printf("    process error mode 0x%x\n", process_mode);
    JAGE_CHECK((process_mode & kQuiet) == kQuiet);
    const jage::test::TempDir dir("platform-bad-image");
    const std::string folder(p::file_name(dir.path()));
    const std::string fake = dir.child("no-image.dll");
    const std::vector<std::uint8_t> bytes = {'M', 'Z', 0, 0, 'n', 'o', ' ', 'i', 'm', 'a', 'g', 'e'};
    JAGE_CHECK(p::write_file(fake, bytes));
    (void)::SetErrorMode(0);
    const DWORD thread_before = ::GetThreadErrorMode();
    p::Library lib;
    std::string error;
    const bool loaded = lib.open(fake, error);
    const DWORD thread_after = ::GetThreadErrorMode();
    (void)::SetErrorMode(process_mode);
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(!loaded && error.starts_with("cannot load " + fake + ": ") && error.ends_with("(error 193)") && error.find("%1") == std::string::npos && thread_after == thread_before);
    // the event log writes a box's event a moment after the box, so the check reads it until a box would long have shown
    const std::wstring needle(folder.begin(), folder.end());
    const std::int64_t read_from = p::monotonic_ns();
    DWORD log_error = 0;
    int popups = popup_events_naming(needle, log_error);
    for (const jage::test::HangDeadline wait(5.0); popups == 0 && wait.open();) {
        p::sleep_ns(50'000'000);
        popups = popup_events_naming(needle, log_error);
    }
    if (popups < 0) std::printf("    the System event log cannot be read (error %lu): the account needs Event Log Readers or administrators\n", static_cast<unsigned long>(log_error));
    else std::printf("    Application Popup events naming the file: %d (the log read for %.2f s)\n", popups, static_cast<double>(p::monotonic_ns() - read_from) / 1e9);
    JAGE_CHECK(popups == 0);
}
#endif

#if defined(JAGE_TEST_LIBRARY_DIR)
// Copies of two libraries with other layouts load and close in turn, as a hot-reloaded module does. AddressSanitizer on macOS used to keep the red zones
// of an unloaded image, and the next copy at the same addresses aborted on its own strings and data.
JAGE_TEST(library, copies_of_two_libraries_load_and_close_in_turn) {
    const jage::test::TempDir dir_tmp_10("platform-library", false);
    const std::string& dir = dir_tmp_10.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string names[2] = {p::shared_library_name("jage_platform_testlib_a"), p::shared_library_name("jage_platform_testlib_b")};
    const int expected[2] = {47, 62};
    std::vector<std::uint8_t> bytes[2];
    for (int k = 0; k < 2; ++k) JAGE_CHECK(p::read_file(p::join(JAGE_TEST_LIBRARY_DIR, names[static_cast<std::size_t>(k)]), bytes[k]));
    for (int i = 0; i < 24; ++i) {
        const std::size_t k = static_cast<std::size_t>(i % 2);
        const std::string copy = p::join(dir, "copy-" + std::to_string(i) + std::string(p::extension(names[k])));
        JAGE_CHECK(p::write_file(copy, bytes[k]));
        p::Library lib;
        std::string error;
        JAGE_CHECK(lib.open(copy, error));
        auto* value = reinterpret_cast<int (*)()>(lib.symbol("jage_platform_testlib_value"));
        JAGE_CHECK(value != nullptr);
        if (value != nullptr) JAGE_CHECK(value() == expected[k]);
        lib.close();
        JAGE_CHECK(!lib.loaded());
        JAGE_CHECK(p::remove_file(copy));
    }
    JAGE_CHECK(p::remove_directory(dir));
}

#if defined(__linux__) && !defined(__ANDROID__)
// A copy of library A kept by its symbol is still mapped after its last close; a symbol no library defines keeps nothing.
JAGE_TEST(library, a_library_kept_by_its_symbol_stays_mapped_after_its_close) {
    static constexpr const char* kNone[] = {"jage_a_symbol_no_library_defines"};
    static constexpr const char* kValue[] = {"jage_platform_testlib_value"};
    JAGE_CHECK(p::keep_libraries_defining(kNone) == 0);
    const jage::test::TempDir dir_tmp_11("platform-keep", false);
    const std::string& dir = dir_tmp_11.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::string name = p::shared_library_name("jage_platform_testlib_a");
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(p::join(JAGE_TEST_LIBRARY_DIR, name), bytes));
    const std::string copy = p::join(dir, "kept-" + name);
    JAGE_CHECK(p::write_file(copy, bytes));
    p::Library lib;
    std::string error;
    JAGE_CHECK(lib.open(copy, error));
    JAGE_CHECK(p::keep_libraries_defining(kValue) == 1);
    lib.close();
    void* still = ::dlopen(copy.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    JAGE_CHECK(still != nullptr);
    if (still != nullptr) {
        auto* value = reinterpret_cast<int (*)()>(::dlsym(still, "jage_platform_testlib_value"));
        JAGE_CHECK(value != nullptr && value() == 47);
        ::dlclose(still);
    }
    JAGE_CHECK(p::remove_file(copy));
    JAGE_CHECK(p::remove_directory(dir));
}
#endif
#endif

JAGE_TEST(machine, the_installed_source_gives_model_cores_memory_and_rising_cpu_times) {
    const jage::core::MachineSource* s = jage::core::machine_source();
    JAGE_CHECK(s != nullptr && s->facts != nullptr && s->cpu != nullptr && s->thermal != nullptr);
    const jage::core::MachineFacts f = s->facts();
    JAGE_CHECK(f.cores > 0 && f.memory_bytes > 0 && !f.platform.empty() && f.os == jage::platform::os_version());
#if defined(__APPLE__) || defined(_WIN32) || defined(__linux__)
    JAGE_CHECK(!f.os.empty());
    // the system's counters move in steps: spin until they moved, at most five seconds
    const jage::core::CpuTimes a = s->cpu();
    jage::core::CpuTimes b = a;
    volatile std::uint64_t spin = 0;
    const std::int64_t until = jage::platform::monotonic_ns() + 5'000'000'000;
    while ((b.total_ns == a.total_ns || b.process_ns - a.process_ns < 100'000'000) && jage::platform::monotonic_ns() < until) {
        for (std::uint64_t i = 0; i < 10'000'000; ++i) spin = spin + i;
        b = s->cpu();
    }
    std::printf("    cpu: process %lld ns, busy %lld ns, total %lld ns over the spin\n", static_cast<long long>(b.process_ns - a.process_ns), static_cast<long long>(b.busy_ns - a.busy_ns), static_cast<long long>(b.total_ns - a.total_ns));
    JAGE_CHECK(a.known && b.known && b.busy_ns > a.busy_ns && b.total_ns > a.total_ns && b.process_ns > a.process_ns && b.process_ns - a.process_ns <= b.busy_ns - a.busy_ns + 50'000'000);
#endif
#if defined(__APPLE__)
    JAGE_CHECK(!f.model.empty() && s->thermal() != jage::core::ThermalState::Unknown);
#endif
}

#if defined(__APPLE__)
// Over a second of spinning the system's busy time stays within 50 ms of this process's CPU time at every one of ten reads.
JAGE_TEST(machine, the_system_busy_time_keeps_up_with_a_spin_at_every_read) {
    const p::SystemCpuTimes a = p::system_cpu_times();
    const std::int64_t process_a = p::process_cpu_ns();
    JAGE_CHECK(a.known && process_a >= 0);
    volatile std::uint64_t spin = 0;
    std::int64_t worst_lag_ns = 0;
    for (int read = 0; read < 10; ++read) {
        const std::int64_t until = p::monotonic_ns() + 100'000'000;
        while (p::monotonic_ns() < until)
            for (std::uint64_t i = 0; i < 100'000; ++i) spin = spin + i;
        const p::SystemCpuTimes b = p::system_cpu_times();
        const std::int64_t process_delta = p::process_cpu_ns() - process_a;
        JAGE_CHECK(b.known && process_delta <= b.busy_ns - a.busy_ns + 50'000'000);
        worst_lag_ns = std::max(worst_lag_ns, process_delta - (b.busy_ns - a.busy_ns));
    }
    std::printf("    busy time lags the process time by at most %lld ns over ten reads\n", static_cast<long long>(worst_lag_ns));
}
#endif

JAGE_TEST(apple_classes, south_symbol_maps_to_label_family) {
    JAGE_CHECK(p::class_from_south_symbol("a.circle") == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(p::class_from_south_symbol("a.circle.fill") == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(p::class_from_south_symbol("b.circle") == p::DeviceClass::GamepadLettersMirrored);
    JAGE_CHECK(p::class_from_south_symbol("b.circle.fill") == p::DeviceClass::GamepadLettersMirrored);
    JAGE_CHECK(p::class_from_south_symbol("xmark") == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(p::class_from_south_symbol("xmark.circle") == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(p::class_from_south_symbol("xmark.circle.fill") == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(p::class_from_south_symbol("") == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(p::class_from_south_symbol("circle") == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(p::class_from_south_symbol("a") == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(p::class_from_south_symbol("b") == p::DeviceClass::GamepadGeneric);
}

JAGE_TEST(input, virtual_pads_report_their_class) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const std::uint32_t p1 = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    const std::uint32_t p2 = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    const std::uint32_t p3 = p::add_virtual_gamepad(p::DeviceClass::GamepadLettersMirrored);
    JAGE_CHECK(p1 != p::kNoGamepad && p2 != p::kNoGamepad && p3 != p::kNoGamepad);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(p1).device_class == p::DeviceClass::GamepadLetters && p::gamepad_info(p1).source == p::GamepadInfoSource::Injected);
    JAGE_CHECK(std::string_view(p::gamepad_info(p1).name) == "Virtual gamepad");
    JAGE_CHECK(p::gamepad_info(p2).device_class == p::DeviceClass::GamepadShapes && p::gamepad_info(p2).source == p::GamepadInfoSource::Injected);
    JAGE_CHECK(p::gamepad_info(p3).device_class == p::DeviceClass::GamepadLettersMirrored && p::gamepad_info(p3).source == p::GamepadInfoSource::Injected);
    JAGE_CHECK(p::gamepad_info_snapshot(p2).device_class == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(p::gamepad_info(p::kMaxGamepads).device_class == p::DeviceClass::None);
    JAGE_CHECK(p::gamepad_info_snapshot(p::kMaxGamepads).device_class == p::DeviceClass::None);
    for (int i = 1; i < static_cast<int>(p::DeviceClass::Count); ++i) {
        const auto cls = static_cast<p::DeviceClass>(i);
        const std::string_view name = p::device_class_name(cls);
        p::DeviceClass parsed = p::DeviceClass::None;
        JAGE_CHECK(!name.empty() && p::device_class_named(name, parsed) && parsed == cls);
    }
    JAGE_CHECK(p::device_class_name(p::DeviceClass::GamepadLettersMirrored) == "gamepad-mirrored");
    JAGE_CHECK(p::device_class_name(p::DeviceClass::PlatformOwn) == "platform");
    p::DeviceClass bad = p::DeviceClass::None;
    JAGE_CHECK(!p::device_class_named("none", bad) && !p::device_class_named("unknown", bad));
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(p1).device_class == p::DeviceClass::None);
}

JAGE_TEST(input, the_last_actuation_sets_the_active_class) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    // establish Touch first so the key -> pad -> jitter sequence starts away from KeyboardMouse
    p::inject_touch(0, p::TouchPhase::Began, 1, 10, 10);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::Touch);
    p::inject_touch(0, p::TouchPhase::Ended, 1, 10, 10);
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    (void)p::poll_events(events);

    int changed = 0;
    p::inject_key(0, p::Key::Space, true);
    (void)p::poll_events(events);
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) { ++changed; JAGE_CHECK(e.device_class == p::DeviceClass::KeyboardMouse); }
    JAGE_CHECK(changed == 1 && p::active_device_class() == p::DeviceClass::KeyboardMouse);

    p::GamepadState st;
    st.connected = true;
    st.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) { ++changed; JAGE_CHECK(e.device_class == p::DeviceClass::GamepadLetters && e.gamepad == pad); }
    JAGE_CHECK(changed == 2 && p::active_device_class() == p::DeviceClass::GamepadLetters && p::active_gamepad() == pad);

    // establish pointer origin without exceeding threshold, then jitter 3 points total
    p::inject_mouse_move(0, 100.0f, 100.0f);
    (void)p::poll_events(events);
    p::inject_mouse_move(0, 102.0f, 101.0f);
    (void)p::poll_events(events);
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) ++changed;
    JAGE_CHECK(changed == 2 && p::active_device_class() == p::DeviceClass::GamepadLetters);

    // deliberate move (> 4 points) switches back to keyboard-mouse
    p::inject_mouse_move(0, 110.0f, 101.0f);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, a_held_stick_counts_once) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(pad != p::kNoGamepad);
    (void)p::poll_events(events);

    p::GamepadState st;
    st.connected = true;
    st.axes[static_cast<int>(p::GamepadAxis::LeftX)] = 0.8f;
    for (int f = 1; f <= 10; ++f) {
        JAGE_CHECK(p::inject_gamepad_state(pad, st));
        if (f == 5) p::inject_key(0, p::Key::E, true);
        if (f == 6) p::inject_key(0, p::Key::E, false);
        (void)p::poll_events(events);
        if (f < 5) JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);
        else JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    }
    // returning below 0.25 re-arms the axis
    st.axes[static_cast<int>(p::GamepadAxis::LeftX)] = 0.1f;
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    st.axes[static_cast<int>(p::GamepadAxis::LeftX)] = 0.6f;
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);

    // Resumed resets armed axes and bumps device_epoch
    p::inject_key(0, p::Key::A, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    const std::uint64_t epoch_before = p::device_epoch();
    p::inject_suspend(1'000'000'000LL);
    (void)p::poll_events(events);
    JAGE_CHECK(p::device_epoch() > epoch_before);
    // stick still held at 0.6 now re-triggers after Resumed reset armed
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, a_pinned_class_does_not_change) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::inject_key(0, p::Key::W, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    p::pin_device_class(p::DeviceClass::GamepadShapes);
    (void)p::poll_events(events);
    JAGE_CHECK(p::pinned_device_class() == p::DeviceClass::GamepadShapes && p::active_device_class() == p::DeviceClass::GamepadShapes);

    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    p::GamepadState st;
    st.connected = true;
    st.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    int changed = 0;
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) ++changed;
    JAGE_CHECK(changed == 0 && p::active_device_class() == p::DeviceClass::GamepadShapes && p::detected_device_class() == p::DeviceClass::GamepadLetters);

    p::pin_device_class(p::DeviceClass::None);
    (void)p::poll_events(events);
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) { ++changed; JAGE_CHECK(e.device_class == p::DeviceClass::GamepadLetters); }
    JAGE_CHECK(changed == 1 && p::pinned_device_class() == p::DeviceClass::None && p::active_device_class() == p::DeviceClass::GamepadLetters);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, a_native_only_key_does_not_switch_from_touch) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::inject_touch(0, p::TouchPhase::Began, 3, 20, 20);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::Touch);

    p::Event native;
    native.type = p::EventType::KeyDown;
    native.key = p::Key::Unknown;
    native.native_key = 1015;
    native.injected = true;
    p::backend::queue_event(native);
    (void)p::poll_events(events);
    int changed = 0;
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) ++changed;
    JAGE_CHECK(changed == 0 && p::active_device_class() == p::DeviceClass::Touch);

    // layout change raises KeyboardLayoutChanged and device_epoch without changing active class
    const std::uint64_t ep = p::device_epoch();
    p::backend::note_keyboard_layout_changed();
    (void)p::poll_events(events);
    int layouts = 0;
    for (const p::Event& e : events) if (e.type == p::EventType::KeyboardLayoutChanged) ++layouts;
    JAGE_CHECK(layouts == 1 && p::device_epoch() > ep && p::active_device_class() == p::DeviceClass::Touch);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, one_change_per_poll_and_the_last_wins) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::inject_touch(0, p::TouchPhase::Began, 9, 5, 5);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::Touch);

    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLettersMirrored);
    p::GamepadState st;
    st.connected = true;
    st.buttons[static_cast<int>(p::GamepadButton::B)] = true;
    p::inject_key(0, p::Key::D, true);
    JAGE_CHECK(p::inject_gamepad_state(pad, st));
    (void)p::poll_events(events);
    int changed = 0;
    for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) { ++changed; JAGE_CHECK(e.device_class == p::DeviceClass::GamepadLettersMirrored); }
    JAGE_CHECK(changed == 1 && p::active_device_class() == p::DeviceClass::GamepadLettersMirrored);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, a_store_report_wins_over_the_system) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    constexpr std::uint32_t slot = 0;
    p::GamepadState hw;
    hw.connected = true;
    hw.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    p::backend::set_gamepad(slot, hw);

    p::GamepadInfo sys;
    sys.device_class = p::DeviceClass::GamepadLetters;
    sys.source = p::GamepadInfoSource::System;
    p::backend::set_gamepad_info(slot, sys);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::GamepadLetters && p::active_device_class() == p::DeviceClass::GamepadLetters);

    p::GamepadInfo store;
    store.device_class = p::DeviceClass::GamepadShapes;
    store.source = p::GamepadInfoSource::Store;
    p::backend::set_gamepad_info(slot, store);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::GamepadShapes && p::gamepad_info(slot).source == p::GamepadInfoSource::Store);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);

    // a later System or Table report does not override Store while connected
    p::backend::set_gamepad_info(slot, sys);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::GamepadShapes && p::gamepad_info(slot).source == p::GamepadInfoSource::Store);

    // disconnect clears Store so the next pad in the slot starts fresh
    p::backend::set_gamepad(slot, p::GamepadState{});
    p::Event disc;
    disc.type = p::EventType::GamepadDisconnected;
    disc.gamepad = slot;
    p::backend::queue_event(disc);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::None);

    p::backend::set_gamepad_info(slot, sys);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::GamepadLetters && p::gamepad_info(slot).source == p::GamepadInfoSource::System);
    p::Event disc2;
    disc2.type = p::EventType::GamepadDisconnected;
    disc2.gamepad = slot;
    p::backend::queue_event(disc2);
    (void)p::poll_events(events);
}

JAGE_TEST(input, a_pad_whose_motors_leave_reach_says_so_and_counts_as_a_device_change) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    constexpr std::uint32_t slot = 1;
    p::GamepadState hw;
    hw.connected = true;
    p::backend::set_gamepad(slot, hw);
    p::GamepadInfo info;
    info.device_class = p::DeviceClass::GamepadLetters;
    info.source = p::GamepadInfoSource::System;
    info.rumble = true;
    p::backend::set_gamepad_info(slot, info);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(slot).rumble);
    // the same info with only rumble changed replaces the slot's and moves the epoch
    const std::uint64_t epoch = p::device_epoch();
    info.rumble = false;
    p::backend::set_gamepad_info(slot, info);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad_info(slot).rumble && p::device_epoch() != epoch);
    p::backend::set_gamepad(slot, p::GamepadState{});
    p::Event disc;
    disc.type = p::EventType::GamepadDisconnected;
    disc.gamepad = slot;
    p::backend::queue_event(disc);
    (void)p::poll_events(events);
}

JAGE_TEST(input, the_table_classifies) {
    JAGE_CHECK(p::backend::classify_gamepad(0x045Eu, 0x02EAu) == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(p::backend::classify_gamepad(0x054Cu, 0x0CE6u) == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(p::backend::classify_gamepad(0x057Eu, 0x2009u) == p::DeviceClass::GamepadLettersMirrored);
    JAGE_CHECK(p::backend::classify_gamepad(0x28DEu, 0x1205u) == p::DeviceClass::Handheld);
    JAGE_CHECK(p::backend::classify_gamepad(0x28DEu, 0x1142u) == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(p::backend::classify_gamepad(0x1234u, 0x5678u) == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(p::backend::classify_gamepad(0x0000u, 0x0000u) == p::DeviceClass::GamepadGeneric);
}

JAGE_TEST(input, the_same_script_gives_the_same_frames_twice) {
    const auto run_once = [] {
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        std::vector<p::Event> events;
        (void)p::poll_events(events);
        p::inject_key(0, p::Key::F1, true);
        (void)p::poll_events(events);
        p::inject_key(0, p::Key::F1, false);
        (void)p::poll_events(events);
        const std::uint32_t pad_a = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
        const std::uint32_t pad_b = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
        (void)p::poll_events(events);
        std::string trace;
        for (int f = 1; f <= 8; ++f) {
            if (f == 2) { p::GamepadState s; s.connected = true; s.buttons[0] = true; (void)p::inject_gamepad_state(pad_a, s); }
            if (f == 3) { p::GamepadState s; s.connected = true; (void)p::inject_gamepad_state(pad_a, s); }
            if (f == 4) { p::GamepadState s; s.connected = true; s.axes[0] = 0.8f; (void)p::inject_gamepad_state(pad_b, s); }
            if (f == 5) p::pin_device_class(p::DeviceClass::Touch);
            if (f == 6) p::inject_key(0, p::Key::Space, true);
            if (f == 7) p::pin_device_class(p::DeviceClass::None);
            (void)p::poll_events(events);
            int changes = 0;
            for (const p::Event& e : events) if (e.type == p::EventType::DeviceClassChanged) ++changes;
            trace += std::to_string(f) + ":" + std::string(p::device_class_name(p::active_device_class())) + "/" +
                     std::string(p::device_class_name(p::detected_device_class())) + "/" + std::to_string(changes) + "\n";
        }
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        (void)p::poll_events(events);
        return trace;
    };
    const std::string first = run_once();
    const std::string second = run_once();
    JAGE_CHECK(first == second && first.find("2:gamepad-letters/") != std::string::npos &&
               first.find("4:gamepad-shapes/") != std::string::npos &&
               first.find("5:touch/") != std::string::npos &&
               first.find("7:keyboard-mouse/") != std::string::npos);
}

JAGE_TEST(input, hardware_does_not_switch_a_scripted_run) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    p::inject_key(0, p::Key::A, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    p::set_class_from_hardware(false);
    p::GamepadState hw;
    hw.connected = true;
    hw.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    p::backend::set_gamepad(0, hw);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    JAGE_CHECK(p::gamepad(0).connected && p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::A)]);

    // injected virtual pad still switches under set_class_from_hardware(false)
    const std::uint32_t vp = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(vp != p::kNoGamepad);
    p::GamepadState vs;
    vs.connected = true;
    vs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(vp, vs));
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::GamepadShapes);

    p::set_class_from_hardware(true);
    p::backend::set_gamepad(0, p::GamepadState{});
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, device_class_cost) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    events.reserve(64);
    (void)p::poll_events(events);
    std::uint32_t slots[p::kMaxGamepads] = {};
    for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
        slots[i] = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
        JAGE_CHECK(slots[i] != p::kNoGamepad);
    }
    (void)p::poll_events(events);
    // warm up queue and frame buffers
    for (int w = 0; w < 16; ++w) {
        for (int e = 0; e < 16; ++e) {
            p::Event ev;
            ev.type = p::EventType::MouseMove;
            ev.x = static_cast<float>(e & 3);
            ev.y = 0.0f;
            ev.injected = true;
            p::backend::queue_event(ev);
        }
        (void)p::backend::drain_events(events);
    }
    const std::size_t cap_before = p::backend::gamepad_info_updates_capacity();
    constexpr int kDrains = 100'000;
    p::alloc_hook::thread_count = 0;
    p::alloc_hook::thread_watch = true;
    std::int64_t elapsed = 0;
    for (int i = 0; i < kDrains; ++i) {
        for (int e = 0; e < 16; ++e) {
            p::Event ev;
            ev.type = p::EventType::MouseMove;
            ev.x = static_cast<float>((i + e) & 3);
            ev.y = 0.0f;
            ev.injected = true;
            p::backend::queue_event(ev);
        }
        const std::int64_t t0 = p::monotonic_ns();
        (void)p::backend::drain_events(events);
        elapsed += p::monotonic_ns() - t0;
    }
    p::alloc_hook::thread_watch = false;
    const std::uint64_t allocs = p::alloc_hook::thread_count;
    const double ns_per_drain = static_cast<double>(elapsed) / static_cast<double>(kDrains);
    std::printf("    device_class_cost: %.1f ns/drain over %d drains (%llu allocs, info_updates cap %zu)\n",
                ns_per_drain, kDrains, static_cast<unsigned long long>(allocs), p::backend::gamepad_info_updates_capacity());
    JAGE_CHECK(p::backend::gamepad_info_updates_capacity() == cap_before);
    if (p::alloc_hook::counts()) JAGE_CHECK(allocs == 0);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, off_thread_gamepad_info_and_concurrent_pin_and_snapshot_do_not_race) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(pad).device_class == p::DeviceClass::GamepadLetters);

    struct Cap {
        std::mutex mu;
        std::vector<std::string> errors;
    } cap;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "platform") {
            auto* c = static_cast<Cap*>(user);
            std::lock_guard lk(c->mu);
            c->errors.emplace_back(d.message);
        }
    };
    jage::core::set_diagnostic_listener(on_diag, &cap, nullptr);
    p::DeviceClass off1 = p::DeviceClass::GamepadLetters, off2 = p::DeviceClass::GamepadLetters;
    p::DeviceClass snap_cls = p::DeviceClass::None;
    jage::test::Thread off_worker([&] {
        off1 = p::gamepad_info(pad).device_class;
        off2 = p::gamepad_info(pad).device_class;
        snap_cls = p::gamepad_info_snapshot(pad).device_class;
    });
    off_worker.join();
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    std::size_t info_errs = 0;
    for (const std::string& m : cap.errors) if (m.find("gamepad_info()") != std::string::npos) ++info_errs;
    JAGE_CHECK(off1 == p::DeviceClass::None && off2 == p::DeviceClass::None && snap_cls == p::DeviceClass::GamepadLetters && info_errs == 1);

    // concurrent pin_device_class + set_gamepad_info + gamepad_info_snapshot against poll_events
    std::atomic<bool> stop{false};
    jage::test::Thread worker([&] {
        const p::DeviceClass cycle[] = {p::DeviceClass::None, p::DeviceClass::GamepadLetters, p::DeviceClass::GamepadShapes, p::DeviceClass::Touch};
        for (int i = 0; !stop.load(std::memory_order_acquire) && i < 2000; ++i) {
            p::pin_device_class(cycle[i & 3]);
            p::GamepadInfo upd;
            upd.device_class = (i & 1) == 0 ? p::DeviceClass::GamepadLetters : p::DeviceClass::GamepadShapes;
            upd.source = p::GamepadInfoSource::System;
            p::backend::set_gamepad_info(0, upd);
            (void)p::gamepad_info_snapshot(0);
            (void)p::gamepad_info_snapshot(pad);
        }
    });
    for (int i = 0; i < 400; ++i) {
        (void)p::poll_events(events);
        (void)p::active_device_class();
        (void)p::pinned_device_class();
        (void)p::device_epoch();
    }
    stop.store(true, std::memory_order_release);
    worker.join();

    p::pin_device_class(p::DeviceClass::GamepadShapes);
    (void)p::poll_events(events);
    JAGE_CHECK(p::pinned_device_class() == p::DeviceClass::GamepadShapes && p::active_device_class() == p::DeviceClass::GamepadShapes);
    p::pin_device_class(p::DeviceClass::None);
    p::Event disc;
    disc.type = p::EventType::GamepadDisconnected;
    disc.gamepad = 0;
    p::backend::queue_event(disc);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, disconnect_with_no_gamepad_or_os_event_on_virtual_slot_preserves_virtual_pad_info) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    p::GamepadState gs;
    gs.connected = true;
    gs.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, gs));
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(pad).device_class == p::DeviceClass::GamepadLetters && p::active_gamepad() == pad);

    // unknown-slot OS disconnect leaves virtual slot 0 intact
    p::Event unknown_disc;
    unknown_disc.type = p::EventType::GamepadDisconnected;
    unknown_disc.gamepad = p::kNoGamepad;
    p::backend::queue_event(unknown_disc);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(pad).device_class == p::DeviceClass::GamepadLetters && p::active_gamepad() == pad);

    // non-injected OS disconnect targeting a slot held by a virtual pad must not wipe virtual pad info or active_gamepad
    p::Event os_disc;
    os_disc.type = p::EventType::GamepadDisconnected;
    os_disc.gamepad = pad;
    os_disc.injected = false;
    p::backend::queue_event(os_disc);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(pad).device_class == p::DeviceClass::GamepadLetters && p::active_gamepad() == pad);

    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input, reset_injected_input_advances_device_epoch_when_changing_active_class) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    p::inject_touch(0, p::TouchPhase::Began, 1, 10.0f, 10.0f);
    (void)p::poll_events(events);
    p::inject_touch(0, p::TouchPhase::Ended, 1, 10.0f, 10.0f);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::Touch);

    const std::uint64_t epoch_before = p::device_epoch();
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    JAGE_CHECK(p::device_epoch() > epoch_before);
}

JAGE_TEST(input, hardware_info_updates_skip_virtual_slot_and_generic_log_fires_only_on_change) {
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    int generic_infos = 0;
    auto prev_sink = [](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Info && d.message.find("classified as gamepad-generic") != std::string_view::npos)
            ++(*static_cast<int*>(user));
    };
    jage::core::set_diagnostic_sink(prev_sink, &generic_infos);

    const std::uint32_t vpad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(vpad != p::kNoGamepad);
    (void)p::poll_events(events);

    p::GamepadInfo hw_generic;
    hw_generic.device_class = p::DeviceClass::GamepadGeneric;
    hw_generic.source = p::GamepadInfoSource::Table;
    hw_generic.vendor = 0x1234;
    hw_generic.product = 0x5678;
    std::snprintf(hw_generic.name, sizeof hw_generic.name, "Unknown Pad");

    // Non-injected hardware update targeting the virtual slot must be ignored and must not log.
    p::backend::set_gamepad_info(vpad, hw_generic);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(vpad).device_class == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(p::gamepad_info(vpad).source == p::GamepadInfoSource::Injected);
    JAGE_CHECK(generic_infos == 0);

    // Repeating the same non-injected GamepadGeneric info on a hardware slot logs once, only on change.
    const std::uint32_t hw_slot = (vpad == 0) ? 1u : 0u;
    p::backend::set_gamepad_info(hw_slot, hw_generic);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(hw_slot).device_class == p::DeviceClass::GamepadGeneric);
    JAGE_CHECK(generic_infos == 1);

    p::backend::set_gamepad_info(hw_slot, hw_generic);
    (void)p::poll_events(events);
    JAGE_CHECK(generic_infos == 1);

    // Clear the hardware slot info before leaving.
    p::backend::set_gamepad_info(hw_slot, p::GamepadInfo{});
    p::reset_injected_input();
    (void)p::poll_events(events);
    jage::test::install_sink();
}

// Bug: the end of a play set every pad's rumble to 0, and the first such call loaded the system's pad service on the window's thread.
JAGE_TEST(input, the_stop_of_rumble_reaches_only_the_pads_that_rumble) {
    struct Log { std::uint32_t calls = 0, index = 99; float low = -1, high = -1; } log;
    p::backend::set_rumble_observer([](std::uint32_t index, float low, float high, void* user) noexcept {
        auto& l = *static_cast<Log*>(user);
        ++l.calls;
        l.index = index; l.low = low; l.high = high;
    }, &log);
    p::stop_gamepad_rumble();
    JAGE_CHECK(log.calls == 0);
    p::set_gamepad_rumble(2, 0.0f, 0.5f);
    p::set_gamepad_rumble(3, 0.5f, 0.0f);
    p::set_gamepad_rumble(3, 0.0f, 0.0f);
    log = {};
    p::stop_gamepad_rumble();
    JAGE_CHECK(log.calls == 1 && log.index == 2 && log.low == 0.0f && log.high == 0.0f);
    p::stop_gamepad_rumble();
    JAGE_CHECK(log.calls == 1);
    p::backend::set_rumble_observer(nullptr, nullptr);
}

JAGE_TEST(input, unfocused_window_ignores_hardware_gamepads_and_mutes_rumble) {
    using T = p::EventType;
    struct RumbleLog {
        std::uint32_t calls = 0;
        std::uint32_t stops = 0;
        float last_low = -1.0f;
        float last_high = -1.0f;
    } rlog;
    const auto observer = [](std::uint32_t index, float low, float high, void* user) noexcept {
        if (index != 0) return;
        auto* log = static_cast<RumbleLog*>(user);
        ++log->calls;
        if (low == 0.0f && high == 0.0f) ++log->stops;
        log->last_low = low;
        log->last_high = high;
    };
    p::backend::set_rumble_observer(observer, &rlog);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    JAGE_CHECK(p::ignore_unfocused_gamepads());
    // Window id 0 matches the windowless focus test so macos-gui's g_has_display stays compatible.
    const p::WindowId win = 0;
    p::set_input_needs_focus(win, true);

    p::GamepadInfo info;
    info.vendor = 0x28DEu;
    info.product = 0x1205u;
    info.source = p::GamepadInfoSource::Table;
    info.device_class = p::DeviceClass::Handheld;
    p::backend::set_gamepad_info(0, info);
    p::GamepadState pad;
    pad.connected = true;
    pad.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    pad.axes[static_cast<int>(p::GamepadAxis::LeftX)] = 0.8f;
    p::backend::set_gamepad(0, pad);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).connected && p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::A)]);
    p::set_gamepad_rumble(0, 0.7f, 0.3f);
    JAGE_CHECK(rlog.last_low == 0.7f && rlog.last_high == 0.3f);

    // Move active device class to KeyboardMouse via an injected key, then blur while holding A.
    p::inject_key(win, p::Key::A, true);
    (void)p::poll_events(events);
    p::inject_key(win, p::Key::A, false);
    (void)p::poll_events(events);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);

    const std::uint32_t stops_before = rlog.stops;
    p::Event blur_ev;
    blur_ev.type = T::WindowBlur;
    blur_ev.window = win;
    p::backend::queue_event(blur_ev);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).connected);
    JAGE_CHECK(!p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::A)]);
    JAGE_CHECK(p::gamepad_released(0, p::GamepadButton::A));
    JAGE_CHECK(rlog.stops > stops_before && rlog.last_low == 0.0f && rlog.last_high == 0.0f);

    // While blurred, background presses and axes read zero, rumble filters to (0, 0), and active class stays KeyboardMouse.
    pad.buttons[static_cast<int>(p::GamepadButton::B)] = true;
    pad.axes[static_cast<int>(p::GamepadAxis::LeftX)] = -0.9f;
    p::backend::set_gamepad(0, pad);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);
    JAGE_CHECK(p::gamepad(0).axes[static_cast<int>(p::GamepadAxis::LeftX)] == 0.0f);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::KeyboardMouse);
    p::set_gamepad_rumble(0, 0.8f, 0.4f);
    JAGE_CHECK(rlog.last_low == 0.0f && rlog.last_high == 0.0f);

    // Virtual pads remain active in input_core while unfocused.
    const std::uint32_t vslot = p::add_virtual_gamepad();
    JAGE_CHECK(vslot < p::kMaxGamepads);
    p::GamepadState vstate;
    vstate.connected = true;
    vstate.buttons[static_cast<int>(p::GamepadButton::X)] = true;
    JAGE_CHECK(p::inject_gamepad_state(vslot, vstate));
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(vslot).buttons[static_cast<int>(p::GamepadButton::X)]);
    p::remove_virtual_gamepad(vslot);

    // Opting out of unfocused pad muting lets hardware pad input through while rumble stays muted.
    p::set_ignore_unfocused_gamepads(false);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);
    p::set_gamepad_rumble(0, 0.9f, 0.5f);
    JAGE_CHECK(rlog.last_low == 0.0f && rlog.last_high == 0.0f);
    p::set_ignore_unfocused_gamepads(true);

    // Refocusing resumes hardware pad input and rumble.
    p::Event focus_ev;
    focus_ev.type = T::WindowFocus;
    focus_ev.window = win;
    p::backend::queue_event(focus_ev);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)] && !p::gamepad_pressed(0, p::GamepadButton::B));
    p::set_gamepad_rumble(0, 0.6f, 0.2f);
    JAGE_CHECK(rlog.last_low == 0.6f && rlog.last_high == 0.2f);

    // application_deactivated blurs all gated windows and stops rumble.
    const std::uint32_t stops_app = rlog.stops;
    p::backend::application_deactivated();
    JAGE_CHECK(rlog.stops > stops_app);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);

    // set_input_needs_focus(0, false) erases 0 from c.blurred too, so re-gating 0 starts focused.
    p::set_input_needs_focus(win, false);
    p::set_input_needs_focus(win, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);
    p::set_gamepad_rumble(0, 0.5f, 0.5f);
    JAGE_CHECK(rlog.last_low == 0.5f && rlog.last_high == 0.5f);

    // suspend_input(true) stops rumble and mutes pads; suspend_input(false) resumes.
    const std::uint32_t stops_susp = rlog.stops;
    p::suspend_input(true);
    JAGE_CHECK(rlog.stops > stops_susp);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);
    p::suspend_input(false);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)] && !p::gamepad_pressed(0, p::GamepadButton::B));
    // what was held is held, not pressed; let go and pressed anew it is a press
    for (const bool down : {false, true}) {
        pad.buttons[static_cast<int>(p::GamepadButton::B)] = down;
        p::backend::set_gamepad(0, pad);
        (void)p::poll_events(events);
        JAGE_CHECK(p::gamepad_pressed(0, p::GamepadButton::B) == down);
    }

    // release_window_secure_input and release_all_secure_input clear gated/blurred state.
    p::backend::window_deactivated(win);
    p::backend::release_window_secure_input(win);
    p::set_input_needs_focus(win, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);
    p::backend::window_deactivated(win);
    p::backend::release_all_secure_input();
    p::set_input_needs_focus(win, true);
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad(0).buttons[static_cast<int>(p::GamepadButton::B)]);

    // Clean up.
    p::set_input_needs_focus(win, false);
    p::set_ignore_unfocused_gamepads(true);
    p::backend::set_gamepad(0, p::GamepadState{});
    p::backend::set_gamepad_info(0, p::GamepadInfo{});
    p::reset_injected_input();
    (void)p::poll_events(events);
    p::backend::set_rumble_observer(nullptr, nullptr);
}

JAGE_TEST(input, xinput_thumbsticks_clamp_to_unit_range_at_int16_min) {
    p::XInputPadSnapshot min_pad;
    min_pad.buttons = static_cast<std::uint16_t>(p::kXInputA | p::kXInputDpadUp);
    min_pad.left_trigger = 255u;
    min_pad.right_trigger = 0u;
    min_pad.thumb_lx = -32768;
    min_pad.thumb_ly = -32768;
    min_pad.thumb_rx = -32768;
    min_pad.thumb_ry = -32768;
    const p::GamepadState g_min = p::translate_xinput_gamepad(min_pad);
    JAGE_CHECK(g_min.connected);
    JAGE_CHECK(g_min.buttons[static_cast<int>(p::GamepadButton::A)] &&
               g_min.buttons[static_cast<int>(p::GamepadButton::DpadUp)] &&
               !g_min.buttons[static_cast<int>(p::GamepadButton::B)]);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::LeftX)] == -1.0f);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::LeftY)] == -1.0f);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::RightX)] == -1.0f);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::RightY)] == -1.0f);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 1.0f);
    JAGE_CHECK(g_min.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.0f);

    p::XInputPadSnapshot max_pad;
    max_pad.thumb_lx = 32767;
    max_pad.thumb_ly = 0;
    max_pad.thumb_rx = -32767;
    max_pad.thumb_ry = 32767;
    const p::GamepadState g_max = p::translate_xinput_gamepad(max_pad);
    JAGE_CHECK(g_max.axes[static_cast<int>(p::GamepadAxis::LeftX)] == 1.0f);
    JAGE_CHECK(g_max.axes[static_cast<int>(p::GamepadAxis::LeftY)] == 0.0f);
    JAGE_CHECK(g_max.axes[static_cast<int>(p::GamepadAxis::RightX)] == -1.0f);
    JAGE_CHECK(g_max.axes[static_cast<int>(p::GamepadAxis::RightY)] == 1.0f);
}

// Files on their way into another program: each once, a file below a listed folder with its folder, and nothing that is not there.
JAGE_TEST(file, files_dragged_out_are_listed_whole_and_once) {
    const jage::test::TempDir dir("platform-drag-out");
    const std::string file = dir.child("wood.png"), folder = dir.child("looks"), inner = dir.child("looks/red.json");
    JAGE_CHECK(p::write_text(file, "wood") && p::create_directories(folder) && p::write_text(inner, "{}"));
    std::vector<std::string> got;
    std::string error;
    p::set_file_drag_out([&got](p::WindowId, const std::vector<std::string>& files, std::string&) { got = files; return true; });
    JAGE_CHECK(p::drag_files_out(0, {file, inner, folder + "/", file}, error) && got == std::vector<std::string>({p::normalize(file), p::normalize(folder)}));
    got.clear();
    JAGE_CHECK(!p::drag_files_out(0, {file, dir.child("none.png")}, error) && error.find("none.png") != std::string::npos && got.empty());
    JAGE_CHECK(!p::drag_files_out(0, {}, error) && !p::drag_files_out(0, {"wood.png"}, error) && got.empty());
    JAGE_CHECK(p::exists(file) && p::exists(inner));
    p::set_file_drag_out({});
}

// Bug: a text file whose type has no program opened in nothing. It opens in the system's text editor, asked after the type's own program.
JAGE_TEST(file, a_text_file_opens_in_the_program_of_its_type_else_in_the_systems_text_editor) {
    const jage::test::TempDir dir("platform-open-text");
    const std::string file = dir.child("Bob.cs");
    JAGE_CHECK(p::write_text(file, "using Jage;\n"));
    std::string asked, error;
    bool typed = true, editor = true;
    p::set_text_opener([&](const std::string& path, bool text_editor, std::string& program) {
        asked += (text_editor ? "editor " : "type ") + std::string(p::file_name(path)) + ";";
        program = text_editor ? "Notepad" : "Code";
        return text_editor ? editor : typed;
    });
    p::TextOpened by;
    JAGE_CHECK(p::open_text_file(file, by, error) && by.program == "Code" && !by.text_editor && asked == "type Bob.cs;");
    asked.clear();
    typed = false;
    JAGE_CHECK(p::open_text_file(file, by, error) && by.program == "Notepad" && by.text_editor && asked == "type Bob.cs;editor Bob.cs;");
    editor = false;
    JAGE_CHECK(!p::open_text_file(file, by, error) && by.program.empty() && !by.text_editor && error == "the system opens no program for " + file);
    asked.clear();
    JAGE_CHECK(!p::open_text_file(dir.child("none.cs"), by, error) && !p::open_text_file(dir.path(), by, error) && asked.empty());
    p::set_text_opener({});
    const bool batch = p::batch_mode();
    p::set_batch_mode(true);
    JAGE_CHECK(!p::open_text_file(file, by, error) && error == "batch mode opens no window");
    p::set_batch_mode(batch);
}

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
// The system's own trash, which the stand-in of the other tests leaves out: a file is in it or in its place, never gone.
JAGE_TEST(file, the_systems_trash_takes_a_file_or_leaves_it_in_place) {
    const jage::test::TempDir dir("platform-trash");
    const std::string file = dir.child("jage trash \xC3\xA4.txt");
    JAGE_CHECK(p::write_text(file, "kept"));
#if defined(__linux__)
    JAGE_CHECK(p::set_env("XDG_DATA_HOME", dir.child("home")));
#endif
    std::string where, error, text;
    const bool went = p::backend::native_trash(file, &where, error);
    if (!went) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(went ? !p::exists(file) : p::exists(file) && !error.empty());
#if defined(__linux__)
    (void)p::unset_env("XDG_DATA_HOME");
    JAGE_CHECK(went && p::read_text(where, text) && text == "kept" && p::exists(dir.child("home/Trash/info/" + std::string(p::file_name(where)) + ".trashinfo")));
#endif
}
#endif

JAGE_TEST(file, a_symbolic_link_names_a_file_or_a_folder_through_forward_slashes) {
    const jage::test::TempDir dir("platform-symlink");
    std::string text;
    JAGE_CHECK(p::create_directories(dir.child("tree/sub/inner")) && p::write_text(dir.child("tree/sub/inner/f.txt"), "linked\n"));
    const bool file_made = p::create_symlink("sub/inner/f.txt", dir.child("tree/file-link"));
    const bool folder_made = p::create_symlink("sub/inner", dir.child("tree/folder-link"));
#if defined(_WIN32)
    // only developer mode grants a link without a privilege; a refusal leaves nothing behind
    if (!file_made || !folder_made) {
        std::printf("    no symbolic link without a privilege on this system\n");
        JAGE_CHECK(file_made || !p::exists(dir.child("tree/file-link")));
        JAGE_CHECK(folder_made || !p::exists(dir.child("tree/folder-link")));
        return;
    }
#endif
    JAGE_CHECK(file_made && folder_made);
    JAGE_CHECK(p::is_link(dir.child("tree/file-link")) && p::read_text(dir.child("tree/file-link"), text) && text == "linked\n");
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(p::is_link(dir.child("tree/folder-link")) && p::is_directory(dir.child("tree/folder-link")) && p::list_directory(dir.child("tree/folder-link"), entries) && entries.size() == 1);
    JAGE_CHECK(p::remove_link(dir.child("tree/folder-link")) && p::remove_link(dir.child("tree/file-link")) && p::exists(dir.child("tree/sub/inner/f.txt")));
}

// a cache of verified files keys rows on file_identity and hashes through read_file_identity: a link at the name is no file, whatever it points to
JAGE_TEST(file, file_identity_reads_a_regular_file_and_refuses_a_link_and_a_folder) {
    const jage::test::TempDir dir("platform-identity");
    JAGE_CHECK(p::create_directories(dir.child("tree/sub")) && p::write_text(dir.child("tree/f.txt"), "four"));
    p::FileIdentity id, read;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::file_identity(dir.child("tree/f.txt"), id) && id.size == 4 && id.modified_ns > 0 && id.changed_ns > 0 && id.file != 0);
    JAGE_CHECK(p::read_file_identity(dir.child("tree/f.txt"), 4, bytes, read) && read == id && std::string(bytes.begin(), bytes.end()) == "four");
    JAGE_CHECK(!p::read_file_identity(dir.child("tree/f.txt"), 3, bytes, read) && bytes.empty());
    JAGE_CHECK(!p::file_identity(dir.child("tree"), id) && !p::read_file_identity(dir.child("tree"), 1 << 20, bytes, read));
    JAGE_CHECK(p::on_local_volume(dir.child("tree/f.txt")) && !p::on_local_volume(dir.child("tree/none")));
    // one drive answers alike for each of its folders, and nothing for a folder that is not there
    std::string drive, below;
    JAGE_CHECK(p::volume_of(dir.path(), drive) && !drive.empty() && p::volume_of(dir.child("tree/sub"), below) && below == drive);
    JAGE_CHECK(!p::volume_of(dir.child("tree/none"), below) && below.empty() && !p::volume_of(dir.child("tree/f.txt"), below));
    // a junction on Windows, a symbolic link elsewhere
    JAGE_CHECK(p::create_directory_link(dir.child("tree/sub"), dir.child("tree/folder-link")));
    JAGE_CHECK(!p::file_identity(dir.child("tree/folder-link"), id) && !p::read_file_identity(dir.child("tree/folder-link"), 1 << 20, bytes, read));
    if (!p::create_symlink("f.txt", dir.child("tree/link"))) {
        std::printf("    no symbolic link to a file without a privilege on this system\n");
        return;
    }
    JAGE_CHECK(p::exists(dir.child("tree/link")) && !p::file_identity(dir.child("tree/link"), id) && !p::read_file_identity(dir.child("tree/link"), 4, bytes, read));
}

// A start that states neither its thread kind nor its program class starts nothing and says so once.
JAGE_TEST(process, an_unstated_thread_or_program_start_is_refused) {
    p::ThreadHandle thread;
    static std::atomic<bool> ran{false};
    ran = false;
    const auto errors = [] { return jage::core::diagnostic_counts().error; };
    const auto before = errors();
    JAGE_CHECK(!p::start_thread_with_stack(p::ThreadKind::Unstated, std::size_t{256} << 10, [](void*) { ran = true; }, nullptr, thread) && !thread.joinable && !ran);
    const std::string_view args[] = {"brief-sleep"};
    p::ProcessResult r;
    p::ProcessWatch watch;
    p::Process child;
    JAGE_CHECK(!p::run_process(p::ProgramClass::Unstated, p::executable_path(), args, r) && !p::run_watched(p::ProgramClass::Unstated, p::executable_path(), args, watch, r));
    JAGE_CHECK(!child.start(p::ProgramClass::Unstated, p::executable_path(), args) && child.pid() == 0 && p::launch_detached(p::ProgramClass::Unstated, p::executable_path(), args) == 0);
    JAGE_CHECK(errors() == before + 5);
    JAGE_CHECK(p::start_thread_with_stack(p::ThreadKind::Service, std::size_t{256} << 10, [](void*) { ran = true; }, nullptr, thread));
    p::join_thread(thread);
    JAGE_CHECK(ran && p::run_process(p::ProgramClass::Engine, p::executable_path(), args, r) && r.exit_code == 0);
}
