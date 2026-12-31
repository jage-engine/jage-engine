// Tests for jage::test::TempDir and jage::platform::ScopedTempDir (manual 01, 02).
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace {

namespace p = jage::platform;

// Restores an environment variable on scope exit.
struct EnvRestore {
    std::string name;
    std::string prior;
    bool had = false;
    explicit EnvRestore(std::string_view n) : name(n), had(p::get_env(n, prior)) {}
    ~EnvRestore() {
        if (had) (void)p::set_env(name, prior);
        else (void)p::unset_env(name);
    }
};

// Redirects the process temp directory to an isolated root for the test's scope.
struct IsolatedTempRoot {
    EnvRestore tmpdir{"TMPDIR"}, tmp{"TMP"}, temp{"TEMP"};
    p::ScopedTempDir dir;
    std::string root;
    explicit IsolatedTempRoot(std::string_view tag) : dir(tag, true, "jage-t-", false), root(dir.path()) {
        (void)p::set_env("TMPDIR", root);
        (void)p::set_env("TMP", root);
        (void)p::set_env("TEMP", root);
    }
};

void make_read_only(const std::string& path) {
#if defined(_WIN32)
    std::wstring w;
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
    if (n > 0) {
        w.resize(static_cast<std::size_t>(n));
        ::MultiByteToWideChar(CP_UTF8, 0, path.data(), static_cast<int>(path.size()), w.data(), n);
        const DWORD attrs = ::GetFileAttributesW(w.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) (void)::SetFileAttributesW(w.c_str(), attrs | FILE_ATTRIBUTE_READONLY);
    }
#else
    (void)::chmod(path.c_str(), p::is_directory(path) ? 0555 : 0444);
#endif
}

// Finds a PID that is guaranteed not alive (avoids colliding with any running process).
std::uint32_t find_dead_pid() {
    for (std::uint32_t candidate = 4000000u; candidate > 200000u; candidate -= 997u) {
        if (candidate != p::current_process_id() && !p::process_alive(candidate)) return candidate;
    }
    return 0;
}

JAGE_TEST(temp, scoped_dir_removes_itself_including_read_only_entries) {
    EnvRestore keep_guard("JAGE_KEEP_TEST_TEMP");
    (void)p::unset_env("JAGE_KEEP_TEST_TEMP");
    std::string dir_path;
    {
        jage::test::TempDir dir("readonly");
        dir_path = dir.path();
        JAGE_CHECK(p::is_directory(dir_path));
        const std::string sub = dir.child("locked-sub");
        JAGE_CHECK(p::create_directories(sub));
        const std::string file = p::join(sub, "data.txt");
        JAGE_CHECK(p::write_text(file, "locked"));
        make_read_only(file);
        make_read_only(sub);
    }
    JAGE_CHECK(!p::exists(dir_path));
}

JAGE_TEST(temp, keep_env_preserves_dir_writes_sentinel_and_blocks_sweep) {
    IsolatedTempRoot iso("keep-iso");
    EnvRestore keep_guard("JAGE_KEEP_TEST_TEMP");
    (void)p::set_env("JAGE_KEEP_TEST_TEMP", "1");
    std::string test_path, probe_path;
    {
        jage::test::TempDir td("keep-test");
        test_path = td.path();
        JAGE_CHECK(p::write_text(td.child("note.txt"), "keep"));
    }
    JAGE_CHECK(p::is_directory(test_path));
    JAGE_CHECK(p::exists(p::join(test_path, ".jage-keep")));
    std::vector<std::string> emitted;
    jage::core::set_diagnostic_sink(
        [](const jage::core::Diagnostic& d, void* user) {
            if (d.subsystem == "platform") static_cast<std::vector<std::string>*>(user)->push_back(std::string(d.message));
        },
        &emitted);
    {
        p::ScopedTempDir sd("keep-probe");
        probe_path = sd.path();
        JAGE_CHECK(p::write_text(sd.child("note.txt"), "keep"));
    }
    jage::test::install_sink();
    JAGE_CHECK(p::is_directory(probe_path));
    JAGE_CHECK(p::exists(p::join(probe_path, ".jage-keep")));
    bool saw_emit = false;
    for (const std::string& m : emitted)
        if (m.find(probe_path) != std::string::npos) saw_emit = true;
    JAGE_CHECK(saw_emit);
    (void)p::unset_env("JAGE_KEEP_TEST_TEMP");
    const std::uint32_t dead = find_dead_pid();
    JAGE_CHECK(dead != 0);
    if (dead != 0) {
        const std::string kept_dead = p::join(iso.root, "jage-t-" + std::to_string(dead) + "-0-kept");
        JAGE_CHECK(p::create_directories(kept_dead) && p::write_text(p::join(kept_dead, ".jage-keep"), "keep\n"));
        p::sweep_dead_temp_dirs("jage-t-");
        JAGE_CHECK(p::is_directory(kept_dead));
    }
}

JAGE_TEST(temp, dead_owner_sweep_removes_stale_dirs_and_leaves_cmake_live_and_foreign_alone) {
    IsolatedTempRoot iso("sweep-iso");
    EnvRestore keep_guard("JAGE_KEEP_TEST_TEMP");
    (void)p::unset_env("JAGE_KEEP_TEST_TEMP");
    const std::uint32_t dead = find_dead_pid();
    JAGE_CHECK(dead != 0);
    if (dead == 0) return;
    const std::string stale_test = p::join(iso.root, "jage-t-" + std::to_string(dead) + "-0-stale");
    const std::string stale_probe = p::join(iso.root, std::string(p::kTempPrefix) + std::to_string(dead) + "-0-stale");
    const std::string live_test = p::join(iso.root, "jage-t-" + std::to_string(p::current_process_id()) + "-999-live");
    const std::string cmake_dir = p::join(iso.root, "jage-t-cmake-deadbeef-sample");
    const std::string foreign = p::join(iso.root, "jage-user-dir");
    JAGE_CHECK(p::create_directories(stale_test) && p::write_text(p::join(stale_test, "a"), "1"));
    JAGE_CHECK(p::create_directories(stale_probe) && p::write_text(p::join(stale_probe, "a"), "1"));
    JAGE_CHECK(p::create_directories(live_test));
    JAGE_CHECK(p::create_directories(cmake_dir));
    JAGE_CHECK(p::create_directories(foreign));
    {
        jage::test::TempDir first_test("trigger-t");
        JAGE_CHECK(!p::exists(stale_test));
        JAGE_CHECK(p::is_directory(stale_probe));
        JAGE_CHECK(p::is_directory(live_test));
        JAGE_CHECK(p::is_directory(cmake_dir));
        JAGE_CHECK(p::is_directory(foreign));
    }
    {
        p::ScopedTempDir first_probe("trigger-p");
        JAGE_CHECK(!p::exists(stale_probe) && p::file_name(first_probe.path()).starts_with(p::kTempPrefix));
        JAGE_CHECK(p::is_directory(live_test));
        JAGE_CHECK(p::is_directory(cmake_dir));
        JAGE_CHECK(p::is_directory(foreign));
    }
}

JAGE_TEST(temp, the_first_temp_dir_sweeps_the_coreclr_pipes_of_dead_processes) {
    IsolatedTempRoot iso("clr-iso");
    EnvRestore keep_guard("JAGE_KEEP_TEST_TEMP");
    (void)p::unset_env("JAGE_KEEP_TEST_TEMP");
    const std::uint32_t dead = find_dead_pid();
    JAGE_CHECK(dead != 0);
    if (dead == 0) return;
    const std::string d = std::to_string(dead), self = std::to_string(p::current_process_id());
    const std::string dead_in = p::join(iso.root, "clr-debug-pipe-" + d + "-1795640594-in");
    const std::string dead_out = p::join(iso.root, "clr-debug-pipe-" + d + "-1795640594-out");
    const std::string dead_socket = p::join(iso.root, "dotnet-diagnostic-" + d + "-1795640594-socket");
    const std::string live_in = p::join(iso.root, "clr-debug-pipe-" + self + "-1795640594-in");
    const std::string other = p::join(iso.root, "clr-debug-pipe-notapid-in");
    for (const std::string* f : {&dead_in, &dead_out, &dead_socket, &live_in, &other}) JAGE_CHECK(p::write_text(*f, "x"));
    {
        p::ScopedTempDir first("trigger-clr");
        JAGE_CHECK(!p::exists(dead_in) && !p::exists(dead_out) && !p::exists(dead_socket));
        JAGE_CHECK(p::exists(live_in) && p::exists(other));
    }
    (void)p::remove_file(live_in);
    (void)p::remove_file(other);
}

JAGE_TEST(temp, move_transfers_ownership_and_remove_now_clears_early) {
    EnvRestore keep_guard("JAGE_KEEP_TEST_TEMP");
    (void)p::unset_env("JAGE_KEEP_TEST_TEMP");
    std::string moved_path;
    {
        jage::test::TempDir a("move-a");
        moved_path = a.path();
        JAGE_CHECK(p::is_directory(moved_path));
        jage::test::TempDir b(std::move(a));
        JAGE_CHECK(a.path().empty());
        JAGE_CHECK(b.path() == moved_path);
        JAGE_CHECK(p::is_directory(moved_path));
        JAGE_CHECK(b.remove_now());
        JAGE_CHECK(!p::exists(moved_path));
    }
    JAGE_CHECK(!p::exists(moved_path));
}

}  // namespace
